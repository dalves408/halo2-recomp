/* Companion bot (co-op development builds only): drives this PC's pad 0 so its player follows the other player
 * through a level and fights next to them, for System Link co-op with one human.
 *
 * It runs inside the pad report (usb_gamepad.c's report filter), reads game state (which lockstep keeps the same on
 * both PCs) and writes only this PC's pad report, which goes to the other PC like a human's input. The one call into
 * the game, the line-of-sight test (the same ray test the AI uses to see a target), runs on the game thread between
 * ticks and only reads the world.
 *
 * Off unless the game is started with -bot (or H2_BOT=1, or as the dedicated server) and data\bot.txt exists
 * (bot_allowed, 2026-12-09). The file is re-read every second: its first word is the order, and any
 * "name=value" words after it change a setting on the fly (the names are in s_set below), e.g.
 *   follow range=30 cover_shield=0.3
 * Orders:
 *   follow   walk the trail the other player walked, stop near them, fight what it can see (default)
 *   hold     stay at this spot, turn and fight
 *   attack   go for the enemies it knows about, with cover when its shields are down
 *   defend   stay close to the other player and only fight what comes near
 *   regroup  come back to the other player, ignoring enemies that are not close; then follow
 *   auto     decides by itself: follows, pushes enemies near the other player, guards them when their shields are
 *            low, holds ground when its own are, catches up when they get far (see bot_step)
 *   lead     goes first along the level (the bot on the hosting PC with a bot following it): drives where the way was
 *            driven, explores past its end, waits for the other player when they fall far behind
 *   off      no input from the bot
 * Orders from the keyboard: on any PC running the game, with the game window in front, F5 follow, F6 hold, F7 attack,
 * F12 auto, F10 regroup. F5 while the other player sits in a vehicle also sends the bot to its back seat (gunner) right away;
 * without it the bot only gets in once the vehicle has moved (a turret never does). The order goes over UDP (port 3081) to data\bot_send.txt's address (an IP or a name) or, without that
 * file, as a broadcast; the PC with the bot takes it until bot.txt's order word changes.
 * Log: data\logs\bot-<time>.log (orders, settings, targets, cover, stuck spots, a status line every 5 s).
 *
 * Game data (TU 1.5): players 0x4F54F4 (0x21C each, unit +0x2C), object headers 0x4ECBD0 (12 each, object +8),
 * actors 0x5020C8 (0x888 each, active +9, unit +0x18). Objects: centre +0x30, parent object +0x14, position +0x64,
 * forward +0x70, body +0xEC, shield +0xF0, team +0x138 (short). Units: aim vector +0x15C, seat +0x1FC, current
 * weapon +0x212 (char), weapons +0x218 (4 object indices), grenade counts +0x23E (2 chars). Weapons: magazine 0
 * rounds unloaded +0x22A, loaded +0x22C. Teams at peace: 0x5020C4 -> +0xC4 bits [a * 16 + b]; game mode 0x4F3218
 * -> +8 (1 campaign); this PC's view: observer camera 0x48BA34 (position, then forward). Line of sight:
 * sub_0016C620 (retail 0x1697C0), stdcall (flags, point*, vector*, ignore object, ignore unit, result*), true when
 * something is hit; the AI's "can see" uses flags 0x84000D. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <ctype.h>

#include "h2_layout.h"
#include "gen/recomp_types.h"

/* split screen: this file is built once per pad. h2_bot.c itself is pad 0 (player 1: data\bot.txt, logs\bot-*.log);
 * h2_bot_p2.c .. h2_bot_p4.c include it with BOT_PAD 1..3 (data\bot2.txt .. bot4.txt, logs\bot2-*.log ..), each
 * with its own state. Pad 0 owns the network (orders, memory to the other PC) and calls the others from its pad
 * filter and game tick. All of them share data\bot_memory: a save first merges what another bot on this PC wrote
 * since (a named mutex keeps two from writing at once). */
#ifndef BOT_PAD
#define BOT_PAD 0
#endif
#if BOT_PAD == 0
#define BOT_FILE_TAG ""
#elif BOT_PAD == 1
#define BOT_FILE_TAG "2"
#elif BOT_PAD == 2
#define BOT_FILE_TAG "3"
#elif BOT_PAD == 3
#define BOT_FILE_TAG "4"
#elif BOT_PAD == 4
#define BOT_FILE_TAG "5"        /* h2_bot_remote.c: a player on another machine, played through a network pad */
#elif BOT_PAD == 5
#define BOT_FILE_TAG "6"        /* h2_bot_remote2.c .. 4.c: more of them, on the same console or others */
#elif BOT_PAD == 6
#define BOT_FILE_TAG "7"
#else
#define BOT_FILE_TAG "8"
#endif

#define BOT_PI 3.14159265f
#define TRAIL_MAX 96
#define BOT_PORT 3081
#define NONE_IDX 0xFFFFFFFFu

typedef struct { float x, y, z; } V3;

enum { BOT_OFF, BOT_FOLLOW, BOT_HOLD, BOT_ATTACK, BOT_DEFEND, BOT_REGROUP, BOT_AUTO, BOT_LEAD, BOT_ORDERS };
static const char *s_order_names[BOT_ORDERS] = { "off", "follow", "hold", "attack", "defend", "regroup", "auto", "lead" };

/* ---- settings: bot.txt "name=value", changed while playing ---- */
typedef struct { const char *name; float value; float def; } Setting;
static Setting s_set[] = {
    { "range", 25, 25 },            /* how far it looks for enemies it can see */
    { "catchup_range", 10, 10 },    /* ...while catching up with the other player */
    { "cover_shield", 0.2f, 0.2f }, /* shields under this with an enemy near: take cover */
    { "back_shield", 0.9f, 0.9f },  /* shields over this: back in */
    { "follow_dist", 1.8f, 1.8f },  /* stops this close to the other player */
    { "face_dist", 3, 3 },          /* farther than this from them: faces where it walks */
    { "turn_yaw", 0.35f, 0.35f },   /* yaw error (rad) for a full stick; smaller turns faster */
    { "turn_pitch", 0.3f, 0.3f },
    { "fire_yaw", 0.08f, 0.08f },   /* fires when lined up this well (or on the target's body, when that is wider) */
    { "fire_pitch", 0.10f, 0.10f },
    { "melee", 1.2f, 1.2f },        /* melee range */
    { "grenade_min", 5, 5 },
    { "grenade_max", 14, 14 },
    { "grenade_every", 9, 9 },      /* seconds between grenades */
    { "grenade_arc", 0.025f, 0.025f }, /* extra pitch (rad) per unit of distance when throwing */
    { "strafe", 1, 1 },             /* 1: side-steps while fighting */
    { "strafe_every", 1.2f, 1.2f },
    { "los", 1, 1 },                /* 1: only shoots what it can see (the game's line-of-sight test) */
    { "attack_dist", 6, 6 },        /* attack: closes in to this */
    { "hold_radius", 1.5f, 1.5f },  /* hold: walks back when pushed farther than this */
    { "reload_frac", 0.35f, 0.35f },/* reloads out of combat under this part of a magazine */
    { "lane", 1, 1 },               /* 1: steps out of the other player's line of fire */
    { "vehicles", 1, 1 },           /* 1: gets in the back of a vehicle the other player drives */
    { "gun_range", 1.6f, 1.6f },    /* on a vehicle's gun: range times this */
    { "gun_fire", 1.5f, 1.5f },     /* ...and the fire tolerance times this (the vehicle bounces) */
    { "lead", 0, 0 },               /* aims ahead of a moving target: ticks of travel per unit of distance */
    { "tether", 14, 14 },           /* auto: never pushes farther than this from the other player */
    { "push_shield", 0.35f, 0.35f },/* auto: pushes an enemy only with shields over this */
    { "guard_shield", 0.35f, 0.35f },/* auto: the other player's shields under this with enemies about: guard them */
    { "memory", 1, 1 },             /* 1: learns each map (data\bot_memory) and uses what it learned */
    { "flank", 1, 1 },              /* auto: 1 = goes round the side of an enemy busy with the other player */
    { "flank_dist", 5, 5 },         /* ...to a point this far to the enemy's side, then closes in */
    { "learn", 1, 1 },              /* 1: adds to the map memory; 0: uses it but learns nothing (test runs) */
    { "solo", 1, 1 },               /* auto: 1 = the other player idle for idle_secs: carries on along the level's learned way forward */
    { "idle_secs", 40, 40 },        /* ...no walking and no looking round for this long counts as idle */
    { "hijack", 1, 1 },             /* 1: on foot, boards (steals) a vehicle an enemy drives near by (a Ghost) */
    { "hijack_range", 12, 12 },     /* ...this close */
    { "drive", 1, 1 },              /* 1: takes any empty vehicle near by and stays in it (vehicle levels), not only to catch up */
    { "drive_range", 12, 12 },      /* ...this close (on vehicle levels, Metropolis: vehicle_range) */
    { "vehicle_range", 40, 40 },    /* vehicle levels: looks this far for a vehicle and prefers one to walking */
    { "turrets", 1, 1 },            /* 1: mans a fixed turret near by while enemies are 10-45 away (learns which spots work) */
    { "turret_range", 9, 9 },       /* ...this close to it */
    { "speedrun", 0, 0 },           /* 1: get to the end fast, alive: shoot on the move, cover only with shields under
                                     * push_shield, no chasing enemies off the way (lead + auto) */
    { "goal", 0, 0 },               /* 1: goal_x / goal_y is where the level goes: exploring heads there */
    { "goal_x", 0, 0 },
    { "goal_y", 0, 0 },
    { "learn_melee", 1, 1 },        /* 1: learns its melee distance per enemy kind and weapon (data\\bot_memory\\_fight.txt);
                                     * 0: uses melee above */
    { "aggressive", 1, 1 },         /* 1: charges in (the user, 2026-12-06: "the way out is to charge and attack multiple
                                     * enemies at once back to back and they are very timid"): pushes at lower shields,
                                     * comes out of cover sooner, closer attack distance; surrounded with no cover spot
                                     * it fights through; grunts, jackals and drones it just runs at. 0: the old caution */
    { "deathmatch_ffa", 1, 1 },     /* multiplayer: 1 every other player is an enemy (free for all); 0 only other teams */
    { "follow_npc", 1, 1 },         /* 1: leading, it follows a friendly AI that walks its way (15 s still: on its own) */
};
enum { S_RANGE, S_CATCHUP, S_COVER, S_BACK, S_FOLLOW, S_FACE, S_TURNY, S_TURNP, S_FIREY, S_FIREP, S_MELEE, S_GMIN, S_GMAX,
       S_GEVERY, S_GARC, S_STRAFE, S_STRAFE_T, S_LOS, S_ATTACK, S_HOLDR, S_RELOAD, S_LANE, S_VEH, S_GUNR, S_GUNF, S_LEAD, S_TETHER, S_PUSH, S_GUARD, S_MEMORY, S_FLANK, S_FLANKD, S_LEARN, S_SOLO, S_IDLE, S_HIJACK, S_HIJACKR, S_DRIVE, S_DRIVER, S_VEHR, S_TURRETS, S_TURRETR, S_SPEED, S_GOAL, S_GOALX, S_GOALY, S_LMELEE, S_AGGR, S_FFA, S_GUIDE, S_COUNT };
#define SET(i) (s_set[i].value)
static int s_mp;              /* the game is multiplayer (game options +8 == 2): other players are the enemies */
static int s_tight_ride;      /* driving a marked road: pass things closer by */
static int s_near_n;          /* campaign: enemies within 32 */
static uint32_t s_noway_unit; static DWORD s_noway_t;   /* campaign: a hidden one no floor leads to (a Ranger over the crates) */
static int s_solo;            /* campaign, this bot alone in it and leading: the slayer fighting and the floor map work here too */
static int s_st_wait;
static int s_newv;            /* the campaign's ways into a Ghost, Warthog, Scorpion and Banshee. H2_BOT_ABV=1: in multiplayer only the red team, 2: only blue (a comparison) */
static int s_newm;            /* only what is simply true everywhere: real magazine sizes, the shotgun's reload and reach */
static int s_newf;            /* the fight fixes found in the campaign (2026-12-26), in multiplayer too: melee distance, sword lunge, no lead with a beam or sniper
                               * rifle, one shot a pull, no rocket at its own feet, off a pick-up that doesn't come up. H2_BOT_AB=1: only the red team, 2: only blue (a comparison) */
#define DMK (s_mp || s_solo)
static DWORD s_think_t;       /* its last turn: none come in a cutscene */
static V3 s_solo_me;          /* where it stands (the floor scan starts here too) */
static uint32_t s_mine_obj;   /* its own unit, for find_enemies */
#define AGGR (SET(S_AGGR) != 0)
#define ATTACK_DIST (AGGR ? 3.5f : SET(S_ATTACK))
#define BACK_SHIELD (AGGR ? 0.6f : SET(S_BACK))
static int s_swarm, s_swarm_n, s_weak_pack;   /* surrounded (3+ seen within 15, or 2 from different sides); all of
                                               * those near are weak kinds (grunt, jackal, drone) */

static int s_mode = -1;            /* -1: no data\bot.txt */
static int s_auto_sub = BOT_FOLLOW; /* auto: what it decided to do last (follow, attack, defend or hold = stand and fight) */
static DWORD s_auto_t;             /* ...and when */
static int s_flank;                /* auto/attack: going round the side of the target (it is busy with the leader) */
static uint32_t s_flank_unit = 0xFFFFFFFFu;
static float s_flank_sign;         /* which side: +1 / -1 of the leader-to-enemy line */
static DWORD s_flank_t;
static DWORD s_noapproach_until; /* auto: closing in on an enemy ran it into a wall: follow the other player's path for a while */
static DWORD s_threat_seen_t;     /* auto: when it last had an enemy to fight (keeps a fight going 3 s past a lost sighting) */
static int s_file_order = -2;      /* the order word bot.txt had last time (a keyboard order holds until it changes) */
static FILE *s_log;
static CRITICAL_SECTION s_log_cs, s_los_cs;
static V3 s_trail[TRAIL_MAX];
static int s_trail_n;
static DWORD s_last_cmd_check, s_last_status, s_last_step;
static DWORD s_melee_press;     /* when melee was pressed */
static uint8_t s_out_buttons, s_out_analog;   /* last computed: digital byte, analog bits (a b x y black white lt rt) */
static int16_t s_out_stick[4];
#ifdef H2_BOT_REMOTE
static float s_rm_track;            /* rad/s the target crosses the view */
#endif
static int s_have_out;
/* stuck detection */
static V3 s_stuck_pos;
static DWORD s_stuck_t, s_unstick_until;
static float s_unstick_dir, s_unstick_fwd;
static int s_stuck_tries, s_throw_count;
static int s_last_k = -1;           /* the last unstick move, and where (learns which one works at a spot) */
static V3 s_last_k_at;
static V3 s_skip_pos;               /* where it last skipped trail points, and how often there */
static int s_skips_here;
static DWORD s_hole_dir_t[3], s_probe_off_until;   /* hole answers in different directions while standing: the floor here is an object */
static V3 s_hole_dir_v[3];
static DWORD s_grenade_t, s_jump_until, s_dive_trig;
static DWORD s_target_since;     /* solo: it stays on a target a good second (between an elite and a sniper it changed ten times in 2 s) */
static uint32_t s_target_obj = NONE_IDX;
/* cover: its own recent positions (one every 0.5 s), and whether it is backing off */
#define CRUMB_MAX 40
static V3 s_crumb[CRUMB_MAX];
static int s_crumb_n, s_retreat;
static DWORD s_crumb_t, s_enemy_seen;
static V3 s_hold_pos;
static int s_hold_set;
/* grenade throw in progress */
static DWORD s_throw_until, s_throw_press;
static V3 s_throw_at;
/* weapons */
static uint32_t s_wpn_obj = NONE_IDX;
static int s_wpn_max;
/* magazine size seen per weapon kind (2026-12-05: Captain switched to an already empty rifle; with no rounds seen in
 * it, it passed for an energy weapon, so it never went for ammo and never switched again) */
static struct { uint32_t tag; int max; } s_magtag[24];
static int s_magtag_n;
static DWORD s_dry_t;   /* since when every weapon it carries is empty */
static const char *tag_name(uint32_t datum);
static int mag_of(uint32_t tag)
{
    int i;
    int mx = 0;
    for (i = 0; i < s_magtag_n; i++) if (s_magtag[i].tag == tag) mx = s_magtag[i].max;
    if (s_newm && tag && mx < 60) {      /* the real sizes: loaded into a game with one shell in the shotgun, it took 1 for a full magazine and never filled it */
        static const struct { const char *k; int n; } full[] = { { "shotgun", 12 }, { "smg", 60 }, { "battle_rifle", 36 }, { "magnum", 12 }, { "covenant_carbine", 18 }, { "sniper_rifle", 4 }, { "needler", 30 }, { "rocket_launcher", 2 } };
        const char *n = tag_name(tag); int k;
        for (k = 0; n && k < 8; k++) if (strstr(n, full[k].k)) return mx > full[k].n ? mx : full[k].n;
    }
    return mx;
}
static void mag_seen(uint32_t tag, int n)
{
    int i;
    if (!tag || n <= 0) return;
    for (i = 0; i < s_magtag_n; i++) if (s_magtag[i].tag == tag) { if (n > s_magtag[i].max) s_magtag[i].max = n; return; }
    if (s_magtag_n < 24) { s_magtag[s_magtag_n].tag = tag; s_magtag[s_magtag_n].max = n; s_magtag_n++; }
}
static DWORD s_reload_t, s_switch_t, s_visible_t, s_unseen_hit;
/* vehicles */
static uint32_t s_my_index = NONE_IDX;
static DWORD s_board_t, s_board_until, s_exit_until;
/* strafing */
/* weapon pickup: the ground weapon it walks to (object index), since when, and ones that did not work out */
static uint32_t s_pick_idx = NONE_IDX;
static DWORD s_maus_hunt, s_maus_in, s_blade_go; static DWORD s_maus_t0; static int s_maus_left = 9, s_maus_rod, s_maus_hn;      /* s_blade_go: at the last few with a sword */
static DWORD s_pick_t, s_pick_scan, s_pick_hold, s_pick_near;
static int s_pick_same, s_pick_ammo0, s_weapon_type = -1;
static int s_pick_want;                 /* deathmatch: the pickup is a weapon it chose to try, not ammo */
static V3 s_pick_at;                    /* the weapon it walks to (stuck spots right at it don't steer it away) */
static int s_pick_on;
static float s_pick_d0;                 /* how far it was when it set off (the time allowed grows with it) */
static uint32_t s_wlook_idx = NONE_IDX; /* deathmatch: a ground weapon it checks it can see (asked with the enemies) */
static V3 s_wlook_at;
#define PICK_BAN_MAX 16
static uint32_t s_pick_ban[PICK_BAN_MAX];
static DWORD s_pick_ban_t[PICK_BAN_MAX];
static DWORD s_strafe_t;
static int s_status_rounds = -1;
/* its own vehicle: the one it goes for / drives, and the driving state */
static uint32_t s_drive_idx = NONE_IDX;
static DWORD s_drive_t, s_drive_scan, s_drive_try_t, s_drive_stuck_t, s_reverse_until, s_drive_exit_t;
static int s_drive_tries, s_vehicle_type = 1;   /* objects of type 1 are vehicles (checked when the leader first rides one) */
static int s_drive_keep;           /* its own vehicle is one it chose to keep (stolen, or "drive"): no getting out near the leader */
static uint32_t s_hijack_idx = NONE_IDX;   /* an enemy's vehicle it is stealing (hold X beside it) */
static DWORD s_hijack_t, s_hijack_try_t, s_hijack_scan;
static int s_hijack_tries;
static V3 s_wr_to; static DWORD s_wr_t;      /* on its way into a Wraith's seat */
static uint32_t s_hood_idx = NONE_IDX; static DWORD s_hood_t, s_hood_off;      /* a tank whose driver it beat out from on top: off it and into its seat */
static int s_drive_side = -1;      /* the side of its last try at its own vehicle */
static int s_board_side = -1, s_board_job;   /* ...and at the leader's vehicle */
static uint32_t s_board_tag, s_board_veh = NONE_IDX;
static uint32_t s_turret_tag[16];  /* vehicle kinds that did not move under full throttle: turrets */
static int s_turret_tag_n;
static uint32_t s_turret_left = NONE_IDX;   /* the turret it just got off */
static uint32_t s_flip_idx = NONE_IDX;  /* an overturned vehicle it is turning back over (hold X beside it) */
static DWORD s_flip_t, s_flip_try_t, s_flip_scan;
static int s_flip_tries;
static V3 s_drive_stuck_pos;
static float s_drive_throttle;
static int s_board_tries;          /* tries to get in the leader's vehicle */
static uint32_t s_noseat_tag[8];   /* vehicle kinds (tags) with no seat for the bot (a Ghost): never tried again */
static int s_noseat_n;
static float s_tether_now = 14;    /* auto's tether this step: longer while the leader rides what it cannot */
static int s_alone;                 /* the other player is dead */
static uint32_t s_dm_ign = 0xFFFFFFFFu;   /* deathmatch: a hidden enemy it could not get at, ignored a while */
static float s_strafe_dir = 1;

/* ---- line of sight: the bot asks, the game thread answers between ticks ---- */
#define LOS_MAX 6
#define LOS_SLOTS (LOS_MAX + 1)    /* the enemies, then the leader */
typedef struct { uint32_t unit; V3 at; } LosAsk;
typedef struct { uint32_t unit; int clear; DWORD t; } LosAnswer;
static LosAsk s_ask[LOS_SLOTS];
static int s_ask_n;
static V3 s_ask_from;
static uint32_t s_ask_self = NONE_IDX;
static DWORD s_ask_t;
static LosAnswer s_answer[LOS_SLOTS];
/* floor probe (openings): asked by the step, cast by the game thread */
static V3 s_probe_from, s_probe_to, s_probe_dir;
static uint32_t s_probe_self = NONE_IDX;
static DWORD s_probe_ask_t, s_probe_ans_t, s_hole_log;
static DWORD s_hole_stop_t;      /* it stopped itself at an opening (not stuck) */
static int s_hole_side;
static DWORD s_lead_blocked_t;   /* an opening or a stuck stopped its walk (exploring turns sooner) */
static int s_probe_hole, s_probe_deep, s_probe_under;   /* under: no floor even under its own feet */
static V3 s_probe_me;
static int s_answer_n;

static float memf(uint32_t a) { return MEMF(a); }
static V3 v3_at(uint32_t a) { V3 v; v.x = memf(a); v.y = memf(a + 4); v.z = memf(a + 8); return v; }

/* this pad's view: the observers' result cameras are 0x118 apart from 0x48BA34, one for each local user that has a
 * player, in user order (sub_00229F00's loop: players globals +0xC + user * 4, skipping -1) */
#ifdef H2_BOT_REMOTE
static uint32_t remote_player(void);
#define MY_PLAYER(g) ((void)(g), remote_player())
#else
#define MY_PLAYER(g) ((g) ? MEM32((g) + 0xC + BOT_PAD * 4) : NONE_IDX)      /* local user BOT_PAD */
static uint32_t cam_addr(void)
{
#if BOT_PAD > 0
    uint32_t g = MEM32(0x4F54F0), k = 0;
    int u;
    if (g)
        for (u = 0; u < BOT_PAD; u++)
            if (MEM32(g + 0xC + u * 4) != NONE_IDX) k++;
    return 0x48BA34u + k * 0x118u;
#else
    return 0x48BA34u;
#endif
}
#endif
static V3 v3(float x, float y, float z) { V3 v; v.x = x; v.y = y; v.z = z; return v; }
static float dist2d(V3 a, V3 b) { float dx = a.x - b.x, dy = a.y - b.y; return sqrtf(dx * dx + dy * dy); }
static float dist3d(V3 a, V3 b) { float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z; return sqrtf(dx * dx + dy * dy + dz * dz); }
static float wrap(float a) { while (a > BOT_PI) a -= 2 * BOT_PI; while (a < -BOT_PI) a += 2 * BOT_PI; return a; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static void bot_path(char *out, size_t n, const char *name)
{
    char exe[MAX_PATH], *slash;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(out, n, "%s%s\\%s", exe, h2_data_name(), name);
}

static void bot_log(const char *fmt, ...)
{
    va_list ap;
    SYSTEMTIME st;
    EnterCriticalSection(&s_log_cs);
    if (!s_log) {
        char name[64], p[MAX_PATH];
        GetLocalTime(&st);
        snprintf(name, sizeof name, "logs\\bot" BOT_FILE_TAG "-%04u%02u%02u-%02u%02u%02u.log", st.wYear, st.wMonth, st.wDay, st.wHour,
                 st.wMinute, st.wSecond);
        bot_path(p, sizeof p, name);
        s_log = fopen(p, "w");
    }
    if (s_log) {
        GetLocalTime(&st);
        fprintf(s_log, "%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_start(ap, fmt);
        vfprintf(s_log, fmt, ap);
        va_end(ap);
        fflush(s_log);
    }
    LeaveCriticalSection(&s_log_cs);
}

static int order_from_word(const char *w)
{
    int i;
    for (i = 0; i < BOT_ORDERS; i++)
        if (!_stricmp(w, s_order_names[i])) return i;
    return -1;
}

static int s_board_now;            /* a follow key pressed while the leader sits in a vehicle: get in now */
static void set_order(int mode, const char *why)
{
    if (mode == BOT_FOLLOW && !strncmp(why, "key", 3)) s_board_now = 1;
    if (mode == s_mode) return;
    if (mode >= 0 || s_mode >= 0) bot_log("[BOT] order: %s (%s)\n", mode < 0 ? "(no bot.txt)" : s_order_names[mode], why);
    s_mode = mode;
    s_trail_n = 0;
    s_retreat = 0;
    s_hold_set = 0;
}

/* The bot is off by default (user, 2026-12-09): a bot.txt left in an install from a bot run made the bot take
 * player 1 on the next normal start. It is read only when the game is started with -bot (the bot PCs' launch
 * scripts), with H2_BOT=1 in the environment, or as the dedicated server (its host-slot bot, h2_server.c). */
static int bot_allowed(void)
{
    static int v = -1;
#if BOT_PAD > 0
    /* players 2-4 (user, 2026-12-09: bots on by default): a bot only when one was added on Choose Profile
     * (Y, h2_bot.c addbot), which writes bot2..4.txt; a normal start clears those left from the last time */
    return 1;
#endif
#ifdef H2_APP
    {   /* the Android app: the settings menu's Bot row (app_menu.c), changed at any time */
        extern int g_app_bot;
        (void)v;
        return g_app_bot;
    }
#endif
    if (v < 0) {
        extern int h2_server_on(void);
        const char *env = getenv("H2_BOT");
        v = h2_server_on() || (env && *env == '1');
#ifndef H2_LINUX_SERVER
        if (!v) {
            const char *cl = GetCommandLineA(), *s = cl;
            while (cl && (s = strstr(s, "-bot")) != NULL) {     /* -bot or --bot, as a word of its own */
                if ((s == cl || s[-1] == ' ' || s[-1] == '-') && (s[4] == 0 || s[4] == ' ' || s[4] == '"')) { v = 1; break; }
                s += 4;
            }
        }
#endif
    }
    return v;
}

/* data\bot.txt: the order and settings; missing file = bot not in use */
static void read_order(void)
{
    char p[MAX_PATH], w[64];
    FILE *f;
    int first = 1, order = -1;
    float seen[S_COUNT];
    int i;
    bot_path(p, sizeof p, "bot" BOT_FILE_TAG ".txt");
    f = bot_allowed() ? fopen(p, "r") : NULL;
    if (!f && !bot_allowed()) {
        static int said;
        FILE *t;
        if (!said && (t = fopen(p, "r")) != NULL) {     /* once: why the file there does nothing */
            fclose(t);
            said = 1;
            fprintf(stderr, "[BOT] data\\bot" BOT_FILE_TAG ".txt is there, but the bot is off: start the game with "
                            "-bot to use it\n");
        }
    }
    if (!f) {
        if (s_mode >= 0 || s_file_order != -1) set_order(-1, "file removed");
        s_file_order = -1;
        return;
    }
    for (i = 0; i < S_COUNT; i++) seen[i] = s_set[i].def;
    { int c0 = fgetc(f); if (c0 == 0xEF) { fgetc(f); fgetc(f); } else if (c0 != EOF) ungetc(c0, f); }      /* saved as UTF-8 with a mark in front (PowerShell): "off" was read as an unknown word, which means follow */
    while (fscanf(f, "%63s", w) == 1) {
        char *eq = strchr(w, '=');
        if (w[0] == '#') { int c; while ((c = fgetc(f)) != EOF && c != '\n'); continue; }
        if (eq) {
            *eq = 0;
            for (i = 0; i < S_COUNT; i++)
                if (!_stricmp(w, s_set[i].name)) { seen[i] = (float)atof(eq + 1); break; }
            if (i == S_COUNT) bot_log("[BOT] bot.txt: unknown setting \"%s\"\n", w);
        } else if (first) {
            order = order_from_word(w);
            if (order < 0) order = BOT_FOLLOW;
        }
        first = 0;
    }
    fclose(f);
    if (order < 0) order = BOT_FOLLOW;
    for (i = 0; i < S_COUNT; i++)
        if (seen[i] != s_set[i].value) {
            bot_log("[BOT] setting %s: %g -> %g\n", s_set[i].name, s_set[i].value, seen[i]);
            s_set[i].value = seen[i];
        }
    if (order != s_file_order) {          /* the file's order changed (or first read): it wins over a keyboard order */
        s_file_order = order;
        set_order(order, "bot.txt");
    }
}

/* a data array (guest pool pointer at `var`): element size +0x24, high water +0x38, data +0x44 */
static int pool(uint32_t var, uint32_t *size, uint32_t *hw, uint32_t *data)
{
    uint32_t p = MEM32(var);
    if (!p) return 0;
    *size = MEM32(p + 0x24); *hw = MEM32(p + 0x38); *data = MEM32(p + 0x44);
    return *data && *size && *size <= 0x4000 && *hw <= 0x4000;
}

static uint32_t object_ptr(uint32_t index)
{
    uint32_t size, hw, data, e;
    if (index == NONE_IDX || !pool(0x4ECBD0, &size, &hw, &data)) return 0;
    if ((index & 0xFFFF) >= hw) return 0;
    e = data + (index & 0xFFFF) * size;
    if (!MEM16(e)) return 0;
    return MEM32(e + 8);
}

static int teams_enemy(int a, int b)
{
    uint32_t opt = MEM32(0x4F3218), alg, bit;
    if (a < 0 || b < 0) return 0;
    if (!opt || MEM32(opt + 8) != 1) return a != b;     /* not campaign */
    if (a >= 16 || b >= 16) return a != b;
    alg = MEM32(0x5020C4);
    if (!alg) return a != b;
    bit = (uint32_t)(a * 16 + b);
    return !(MEM32(alg + 0xC4 + (bit >> 5) * 4) & (1u << (bit & 31)));
}

/* the players' units: mine is the one at this PC's camera (or, in a vehicle, the one it was last time), the leader
 * the other one */
static int find_units(uint32_t *mine, uint32_t *leader, uint32_t *mine_idx, uint32_t *leader_idx, V3 cam)
{
    uint32_t size, hw, data, i, best = 0, best_idx = NONE_IDX, kept = 0;
    uint32_t objs[16], idxs[16];
    int n = 0, k;
    float best_d = 1e9f;
    *mine = *leader = 0; *mine_idx = *leader_idx = NONE_IDX;
    if (!pool(0x4F54F4, &size, &hw, &data)) return 0;
    for (i = 0; i < hw && n < 16; i++) {
        uint32_t e = data + i * size, idx = MEM32(e + 0x2C), obj;
        if (!MEM16(e)) continue;
        obj = object_ptr(idx);
        if (!obj) continue;
        objs[n] = obj; idxs[n] = idx; n++;
        {
            float d = dist3d(v3_at(obj + 0x64), cam);
            if (d < best_d) { best_d = d; best = obj; best_idx = idx; }
        }
        if (idx == s_my_index) kept = obj;
    }
    {   /* the game's own local player slot (players globals 0x4F54F0 +0xC: local user 0's player). 2026-12-05 Captain:
         * driving, the chase camera sat next to the other bot, which then counted as "mine" (it steered from their
         * place, called its vehicle gone, and stopped once they were apart) */
        uint32_t g = MEM32(0x4F54F0), pidx = MY_PLAYER(g);
        if (pidx != NONE_IDX && (pidx & 0xFFFF) < hw) {
            uint32_t e = data + (pidx & 0xFFFF) * size, idx = MEM32(e + 0x2C), obj = MEM16(e) ? object_ptr(idx) : 0;
            /* multiplayer, its own player is there with no body: dead. The camera then follows someone else, and the
             * nearest body took their place as "mine" (2026-12-20 CTF: a dead bot "had the flag" another carried) */
            if (s_mp && MEM16(e) && !obj) return 0;
            if (obj) {
                for (k = 0; k < n; k++) if (objs[k] == obj) break;
                if (k < n) { best = obj; best_idx = idx; best_d = 0; }
            }
        }
    }
    if (best && best_d < 1.5f) {
        s_my_index = best_idx;
    } else if (kept && MEM32(kept + 0x14) != NONE_IDX) {
        best = kept; best_idx = s_my_index;      /* in a vehicle: the camera is behind it */
    } else {
        return 0;                                /* menus, cutscenes: hands off */
    }
    *mine = best; *mine_idx = best_idx;
    for (k = 0; k < n; k++)
        if (objs[k] != best) { *leader = objs[k]; *leader_idx = idxs[k]; break; }
    return 1;
}

/* ---- line of sight on the game thread ---- */
void sub_0016C620(void);
static float s_ray_t, s_ray_nz;
static int ray_test(uint32_t ignore_obj, uint32_t target, V3 from, V3 to, uint32_t flags)
{
    uint32_t sa = g_eax, sb = g_ebx, sc = g_ecx, sd = g_edx, ss = g_esi, sdi = g_edi, sp = g_esp, sbp = g_ebp,
             sseh = g_seh_ebp, sfl = g_eflags;
    RecompXmm x[8];
    double fp[8];
    int fpt = g_fp_top, fcmp = g_fp_cmp;
    uint16_t fcw = g_fp_control_word, fcc = g_fp_cc;
    uint32_t base, i, hit;
    x[0] = g_xmm0; x[1] = g_xmm1; x[2] = g_xmm2; x[3] = g_xmm3; x[4] = g_xmm4; x[5] = g_xmm5; x[6] = g_xmm6; x[7] = g_xmm7;
    memcpy(fp, (const void *)g_fp_stack, sizeof fp);
    base = (g_esp - 0x600) & ~15u;           /* below everything the interrupted code uses */
    MEMF(base) = from.x; MEMF(base + 4) = from.y; MEMF(base + 8) = from.z;
    MEMF(base + 0x10) = to.x - from.x; MEMF(base + 0x14) = to.y - from.y; MEMF(base + 0x18) = to.z - from.z;
    for (i = 0; i < 0x200; i++) MEM8(base + 0x20 + i) = 0;
    MEM16(base + 0x20 + 0x24) = 0xFFFF;
    g_esp = base;
    PUSH32(g_esp, base + 0x20);
    PUSH32(g_esp, target);
    PUSH32(g_esp, ignore_obj);
    PUSH32(g_esp, base + 0x10);
    PUSH32(g_esp, base);
    /* the AI's "can see" flags 0x84000D without 8 (objects): an object test runs collision code on each object the
     * ray passes, which on this PC only nudged resting physics objects (dropped weapons, ~0.001) and split the
     * two PCs' worlds (Cairo 2026-12-04, desync at the level end). Level geometry (1, 2) and instances (4) only. */
    PUSH32(g_esp, flags);
    PUSH32(g_esp, 0x0013ABCAu);              /* a return address (not used: the call returns here) */
    sub_0016C620();
    hit = g_eax & 0xFF;
    s_ray_t = MEMF(base + 0x24); s_ray_nz = MEMF(base + 0x50);       /* where along the ray, and how level the surface is */
    g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
    g_eflags = sfl;
    g_xmm0 = x[0]; g_xmm1 = x[1]; g_xmm2 = x[2]; g_xmm3 = x[3]; g_xmm4 = x[4]; g_xmm5 = x[5]; g_xmm6 = x[6]; g_xmm7 = x[7];
    memcpy((void *)g_fp_stack, fp, sizeof fp);
    g_fp_top = fpt; g_fp_cmp = fcmp; g_fp_control_word = fcw; g_fp_cc = fcc;
    return !hit;
}
static int ray_clear(uint32_t ignore_obj, uint32_t target, V3 from, V3 to)
{
    return ray_test(ignore_obj, target, from, to, 0x00840005u);
}
/* sight to an enemy. Deathmatch adds objects (8): crates, barriers, doors and vehicles are objects, and without them
 * the bots fired through them (2026-12-08, 12-bot a test PC run: ~100 "4 s of firing did not hurt it" per bot in 2 h, many
 * at 2-4 units). Co-op keeps level geometry only (the object test nudged resting physics objects and split the two
 * PCs' worlds); in System Link the host's world is the one that counts. */
#ifdef H2_BOT_REMOTE
static void nav_air_check(uint32_t ignore_obj);
#endif
static int sight_clear(uint32_t ignore_obj, uint32_t target, V3 from, V3 to)
{
    return ray_test(ignore_obj, target, from, to, DMK ? 0x0084000Du : 0x00840005u);
}

static void nav_link_check(void);
void h2_ng_scan(const char *map, DWORD now);      /* h2_nav_grid.inc, in pad 0's */
static char s_mem_map[64];
static void ng_stuck(DWORD now);
static DWORD s_ng_follow_t, s_ng_drop_t;      /* s_ng_drop_t: its next step is meant to leave the floor (a drop, a leap, a lift) */
static int ng_on(void);
/* called by the co-op tick hook at the end of every game tick (game thread); pad 0's calls the other pads' */
/* work that casts rays, asked for by the bot's own thread: the game's collision code may only run on the game thread (from
 * the bot's thread both hung in it, 2026-12-25). The bot's thread waits for it, 80 ms at most; 0: not done */
static volatile LONG s_gt_state;       /* 1 asked, 2 running, 3 done */
static void (*s_gt_fn)(void);
static int gt_run(void (*fn)(void))
{
    DWORD t0 = GetTickCount();
    s_gt_fn = fn;
    InterlockedExchange(&s_gt_state, 1);
    while (s_gt_state != 3) {
        if (GetTickCount() - t0 > 80 && InterlockedCompareExchange(&s_gt_state, 0, 1) == 1) return 0;
        Sleep(1);
    }
    InterlockedExchange(&s_gt_state, 0);
    return 1;
}
/* what is right in front of a rocket's muzzle. The bot's own thread only asks and reads: the ray itself is cast by the game tick
 * (cast from the bot's thread it ran the game's collision code while the main thread drew: two crashes in Gravemind, 2026-12-29) */
static V3 s_rk_from, s_rk_to, s_rk_at; static DWORD s_rk_ask_t, s_rk_ans_t; static int s_rk_ans; static float s_rk_d;
static void rk_tick(DWORD now)      /* game thread */
{
    V3 a, b; int fresh, clear;
    EnterCriticalSection(&s_los_cs); a = s_rk_from; b = s_rk_to; fresh = s_rk_ask_t && now - s_rk_ask_t < 200; LeaveCriticalSection(&s_los_cs);
    if (!fresh) return;
    clear = ray_test(NONE_IDX, NONE_IDX, a, b, 0x00840005u);
    EnterCriticalSection(&s_los_cs); s_rk_ans = clear != 0; s_rk_d = s_ray_t * dist3d(a, b); s_rk_at = b; s_rk_ans_t = now; LeaveCriticalSection(&s_los_cs);
}
static int rk_front(V3 from, V3 to, DWORD now)      /* bot's thread: 1 clear, 0 blocked, -1 no answer for this aim yet */
{
    int r = -1;
    EnterCriticalSection(&s_los_cs);
    s_rk_from = from; s_rk_to = to; s_rk_ask_t = now;
    if (s_rk_ans_t && now - s_rk_ans_t < 200 && dist3d(s_rk_at, to) < 1.0f) r = s_rk_ans;
    LeaveCriticalSection(&s_los_cs);
    return r;
}
#if BOT_PAD == 0
void h2_bots_hidden_update(void);   /* below: bots in the background */
#endif
#if BOT_PAD == 0
#include "h2_ckpt.inc"
void (*g_h2_bot_remote_tick[4])(void);     /* set by h2_bot_remote.c .. h2_bot_remote4.c where they are built in */
int (*g_h2_bot_remote_info[4])(int *delay_ms);
void h2_bot_game_tick(void)
#elif BOT_PAD == 1
void h2_bot2_game_tick(void)
#elif BOT_PAD == 2
void h2_bot3_game_tick(void)
#elif BOT_PAD == 3
void h2_bot4_game_tick(void)
#elif BOT_PAD == 4
void h2_bot5_game_tick(void)
#elif BOT_PAD == 5
void h2_bot6_game_tick(void)
#elif BOT_PAD == 6
void h2_bot7_game_tick(void)
#else
void h2_bot8_game_tick(void)
#endif
{
    LosAsk ask[LOS_SLOTS];
    LosAnswer ans[LOS_SLOTS];
    V3 from;
    uint32_t self;
    int n, i;
    DWORD now;
#if BOT_PAD == 0
    ckp_tick();
    { extern void h2_bot2_game_tick(void), h2_bot3_game_tick(void), h2_bot4_game_tick(void);
      h2_bot2_game_tick(); h2_bot3_game_tick(); h2_bot4_game_tick();
      for (i = 0; i < 4; i++) if (g_h2_bot_remote_tick[i]) g_h2_bot_remote_tick[i](); }
    h2_bots_hidden_update();   /* bots in the background: player 1 alone on screen (h2_interp.c, patch 50) */
#endif
    if (InterlockedCompareExchange(&s_gt_state, 2, 1) == 1) { s_gt_fn(); InterlockedExchange(&s_gt_state, 3); }
    if (s_solo) rk_tick(GetTickCount());
    if (s_mode <= BOT_OFF || SET(S_LOS) == 0) return;
    now = GetTickCount();
    if (s_mp) nav_link_check();
    if (DMK) h2_ng_scan(s_mem_map, now);
    EnterCriticalSection(&s_los_cs);
    n = now - s_ask_t < 500 ? s_ask_n : 0;
    memcpy(ask, s_ask, sizeof ask); from = s_ask_from; self = s_ask_self;
    {
        V3 pf = s_probe_from, pt = s_probe_to, pm = s_probe_me;
        uint32_t ps = s_probe_self;
        int fresh = now - s_probe_ask_t < 200 && ps != NONE_IDX;
        LeaveCriticalSection(&s_los_cs);
        if (fresh) {
            int hole = ray_clear(ps, NONE_IDX, pf, pt);      /* clear all the way down: nothing to stand on */
            int deep = 0, under = 0;
            if (hole) {                                      /* ...and on down to 5 under the feet: a deep drop */
                V3 pd = pt, mt = pm;
                pd.z -= 3.4f;
                deep = ray_clear(ps, NONE_IDX, pt, pd);
                /* the same ray under its own feet: clear there too means the floor it stands on is an object (the
                 * ray skips objects): the answers here say nothing (2026-12-06, Outskirts crash site: 228 false
                 * openings in 20 min) */
                mt.z -= 2.5f;
                under = ray_clear(ps, NONE_IDX, pm, mt);
            }
            EnterCriticalSection(&s_los_cs);
            s_probe_hole = hole; s_probe_deep = deep; s_probe_under = under; s_probe_ans_t = now;
            LeaveCriticalSection(&s_los_cs);
#ifdef H2_BOT_REMOTE
            nav_air_check(ps);
#endif
        }
    }
    if (!n || self == NONE_IDX) return;
    for (i = 0; i < n; i++) {
        ans[i].unit = ask[i].unit;
        ans[i].clear = object_ptr(ask[i].unit) ? sight_clear(self, ask[i].unit, from, ask[i].at) : 0;
        ans[i].t = now;
    }
    EnterCriticalSection(&s_los_cs);
    memcpy(s_answer, ans, sizeof ans); s_answer_n = n;
    LeaveCriticalSection(&s_los_cs);
}

/* -1 unknown, 0 blocked, 1 clear */
static int los_of(uint32_t unit, DWORD now)
{
    int i, r = -1;
    if (SET(S_LOS) == 0) return 1;
    EnterCriticalSection(&s_los_cs);
    for (i = 0; i < s_answer_n; i++)
        if (s_answer[i].unit == unit && now - s_answer[i].t < 400) { r = s_answer[i].clear; break; }
    LeaveCriticalSection(&s_los_cs);
    return r;
}

/* team games (see "team play"): the variant has teams; this bot's team (player record +0xC0) */
static struct { DWORD t; uint8_t a, d; } s_btn_ring[128];   /* the last presses, for the drop log */
static unsigned s_btn_ri;
static int s_ob_mode, s_ob_carry;   /* objectives: the game type (OB_*), what it carries (1 flag, 2 ball, 3 bomb) */
static DWORD s_ob_x;              /* hold X (pick it up) until 0.4 s after this */
static int s_ob_urgent;           /* the objective comes before fights: move on it and shoot on the way */
static float ob_bonus(int sl);
static int s_team, s_tm_my = -1;
static float s_tm_pk, s_tm_pd, s_tm_ak, s_tm_ad;   /* learned on this map: kills / deaths paired and alone */
/* objective choices learned per map (user 2026-12-20: "make sure your rules are the foundation with them being able
 * to learn and improvise their own strategy"). Each rule written from a test is one option of a few; the written one
 * starts ahead (a head start of 3 tries, 2 good), the others are tried now and then, and whichever has done best on
 * this map is used. Saved with the map memory ("obl" lines). */
enum { OBL_ROUTE, OBL_HOME, OBL_GUARD, OBL_N };
#define OBL_ARMS 3
static const struct { const char *key; int arms, def; const char *name[OBL_ARMS]; } s_obl_def[OBL_N] = {
    { "carry_route", 3, 1, { "straight (deaths cost nothing)", "round the deadly places", "far round the deadly places" } },
    { "home_flag_out", 2, 0, { "hide near home", "go after our flag myself" } },
    { "bomb_guard", 3, 1, { "guard from 4 m", "guard from 7 m", "guard from 11 m" } },
};
static int s_obl_ok[OBL_N][OBL_ARMS], s_obl_fail[OBL_N][OBL_ARMS];
static int s_obl_route = 1, s_obl_home = -1, s_obl_guard = -1, s_obl_carry_ok;   /* this carry's / plant's options */
static int obl_pick(int c);
static void obl_result(int c, int a, int ok, const char *why);
static void tm_match_end(void);
static int s_fix_match;   /* a fixed bot difficulty in this match (below) */
static int tm_claimed(V3 p, float my_d, DWORD now);

/* the enemies (through the actors) within `range`, nearest first */
typedef struct { uint32_t unit, obj; V3 at; float d; int los, slot; } Enemy;   /* slot: player slot, -1 an AI */
static int s_fire_chances, s_fire_ticks;
/* a target 4 s of firing did not hurt (the game says it is in view from the eye, but the shots hit a barrier, the
 * deck or the floor: a Ghost's guns sit lower than the eye): left alone for 15 s, longer each time. 2026-12-05 both
 * bots sat on Ghosts on Metropolis's bridge firing at one enemy for over a minute. */
#define IGN_MAX 8
static uint32_t s_ign_unit[IGN_MAX];
static DWORD s_ign_until[IGN_MAX];
static int s_ign_n[IGN_MAX];
static V3 s_ign_at[IGN_MAX], s_ign_me;      /* campaign: blocked from HERE: from 3 units on it counts again */
static uint32_t s_hurt_unit = 0xFFFFFFFFu;
static float s_hurt_hp;
static DWORD s_hurt_ms, s_hurt_last;
static float s_back_solo;       /* cover taken from this much shield: back in well over it, not flicking in and out */
static DWORD s_solo_in;       /* solo: shots do nothing from here (a crate in the way): nearer until then */
static DWORD s_key_t;      /* campaign: on the Key (Quarantine Zone), a floor under way */
static DWORD s_solo_swap;     /* solo: a poor or empty gun is in hand to be changed for one on the floor: no switching back until then */
static int target_ignored(uint32_t unit, DWORD now)
{
    int i;
    for (i = 0; i < IGN_MAX; i++) if (s_ign_unit[i] == unit && now < s_ign_until[i]) return !(s_solo && dist3d(s_ign_me, s_ign_at[i]) > 3.0f);
    return 0;
}
static DWORD s_boss_hold;   /* his shield is up: no shots at it */
static DWORD s_boss_t;      /* campaign: Tartarus: his shield takes the shots for now, on with it */
static void target_no_effect(uint32_t unit, float d, DWORD now)
{
    int i, slot = 0, n;
    if (s_boss_t && now - s_boss_t < 1000) return;
    for (i = 0; i < IGN_MAX; i++) {
        if (s_ign_unit[i] == unit) { slot = i; break; }
        if (s_ign_until[i] < s_ign_until[slot]) slot = i;
    }
    if (s_ign_unit[slot] != unit) { s_ign_unit[slot] = unit; s_ign_n[slot] = 0; }
    n = ++s_ign_n[slot];
    s_ign_until[slot] = now + 15000u * (n < 4 ? n : 4); s_ign_at[slot] = s_ign_me;
    bot_log("[BOT] target %08X at %.1f: 4 s of firing did not hurt it (shots blocked from here): leaving it %d s\n",
            unit, d, 15 * (n < 4 ? n : 4));
}
static DWORD s_ram_log;   /* steps with a target, and those it fired in (status line) */
static int find_enemies(V3 me, int my_team, float range, Enemy *out, int max)
{
    uint32_t size, hw, data, i;
    Enemy all[64];
    int n = 0, j, k;
    if (!pool(0x5020C8, &size, &hw, &data)) hw = 0;
    for (i = 0; i < hw && n < 64; i++) {
        uint32_t e = data + i * size, unit, obj;
        Enemy en;
        if (!MEM16(e) || !MEM8(e + 9)) continue;
        unit = MEM32(e + 0x18);
        obj = object_ptr(unit);
        if (!obj) continue;
        if (!teams_enemy(my_team, (int16_t)MEM16(obj + 0x138))) continue;
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f) continue;   /* dead, still falling */
        en.unit = unit; en.obj = obj; en.at = v3_at(obj + 0x30); en.d = dist3d(en.at, me); en.los = -1; en.slot = -1;
        if (MEM32(obj + 0x14) != NONE_IDX) en.at.z += 0.3f;   /* driving (a Ghost): the driver, above the vehicle */
        if (en.d >= range || fabsf(en.at.z - me.z) > 8.0f) continue;
        all[n++] = en;
    }
    /* deathmatch (the user, 2026-12-07): the other players are the enemies */
    if (s_mp && pool(0x4F54F4, &size, &hw, &data)) {
        for (i = 0; i < hw && n < 64; i++) {
            uint32_t e = data + i * size, unit = MEM32(e + 0x2C), obj;
            Enemy en;
            if (!MEM16(e) || !(obj = object_ptr(unit)) || obj == s_mine_obj) continue;
            if (s_team ? (int16_t)MEM16(e + 0xC0) == s_tm_my : SET(S_FFA) == 0 && (int16_t)MEM16(obj + 0x138) == my_team) continue;
            if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f) continue;
            en.unit = unit; en.obj = obj; en.at = v3_at(obj + 0x30); en.d = dist3d(en.at, me); en.los = -1; en.slot = (int)i;
            if (MEM32(obj + 0x14) != NONE_IDX) en.at.z += 0.3f;
            if (en.d >= range || fabsf(en.at.z - me.z) > 12.0f) continue;
            all[n++] = en;
        }
    }
    for (j = 1; j < n; j++) {                       /* nearest first */
        Enemy t = all[j];
        for (k = j; k > 0 && all[k - 1].d > t.d; k--) all[k] = all[k - 1];
        all[k] = t;
    }
    if (n > max) n = max;
    memcpy(out, all, sizeof all[0] * n);
    return n;
}

/* Flood infection forms: the game keeps them as creatures (object type 12), not as units of an actor each, so the list above never
 * had them: Captain stood still with "enemies 0" while eight of them ate his shields and then him (Oracle's lab, 2026-12-28; the 0.14
 * steps of run 1's Flood levels too). Campaign only: the nearest one within `r`, a target of its own (not in the crowd counts) */
static Enemy s_tiny_e; static int s_tiny_n;
static int tiny_obj(uint32_t obj) { const char *n = obj ? tag_name(MEM32(obj)) : NULL; return n && strstr(n, "infection") != NULL; }
static int tiny_find(V3 me, float r)
{
    uint32_t size, hw, data, i; float bd = r;
    s_tiny_n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, o; V3 at; float d;
        if (!MEM16(e) || MEM8(e + 3) != 12 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.0f) continue;
        at = v3_at(o + 0x30); d = dist3d(at, me);
        if (d >= r || fabsf(at.z - me.z) > 2.0f || !tiny_obj(o)) continue;
        s_tiny_n++;
        if (d < bd) { bd = d; s_tiny_e.unit = ((uint32_t)MEM16(e) << 16) | i; s_tiny_e.obj = o; s_tiny_e.at = at; s_tiny_e.d = d; s_tiny_e.los = -1; s_tiny_e.slot = -1; }
    }
    return s_tiny_n;
}

/* grenade safety (2026-12-05, the user: on the Arbiter level it threw grenades in closed rooms and killed the player
 * and friendlies): a friendly AI (any live actor not on an enemy team) or the other player within `r` of the landing
 * point, or within 2.5 of the throw's line, stops the throw. Returns what stopped it, NULL when clear. */
static float seg_dist2d(V3 p, V3 a, V3 b)
{
    float abx = b.x - a.x, aby = b.y - a.y, l2 = abx * abx + aby * aby, t = 0, dx, dy;
    if (l2 > 0.0001f) { t = ((p.x - a.x) * abx + (p.y - a.y) * aby) / l2; t = t < 0 ? 0 : t > 1 ? 1 : t; }
    dx = a.x + abx * t - p.x; dy = a.y + aby * t - p.y;
    return sqrtf(dx * dx + dy * dy);
}
static const char *grenade_unsafe(int my_team, uint32_t mine, V3 from, V3 at, float r, const V3 *lead)
{
    uint32_t size, hw, data, i;
    if (lead && (dist3d(*lead, at) < r || (seg_dist2d(*lead, from, at) < 2.5f && fabsf(lead->z - at.z) < 4.0f))) return "the other player is near";
    if (!pool(0x5020C8, &size, &hw, &data)) return NULL;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        V3 p;
        if (!MEM16(e) || !MEM8(e + 9) || !(obj = object_ptr(MEM32(e + 0x18))) || obj == mine) continue;
        if (teams_enemy(my_team, (int16_t)MEM16(obj + 0x138))) continue;
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f) continue;
        p = v3_at(obj + 0x30);
        if (dist3d(p, at) < r || (seg_dist2d(p, from, at) < 2.5f && fabsf(p.z - at.z) < 4.0f)) return "a friendly is near";
    }
    if (s_team && pool(0x4F54F4, &size, &hw, &data))   /* team game: teammates */
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, obj;
            V3 p;
            if (!MEM16(e) || (int16_t)MEM16(e + 0xC0) != s_tm_my || !(obj = object_ptr(MEM32(e + 0x2C))) || obj == mine) continue;
            if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f) continue;
            p = v3_at(obj + 0x30);
            if (dist3d(p, at) < r || (seg_dist2d(p, from, at) < 2.5f && fabsf(p.z - at.z) < 4.0f)) return "a teammate is near";
        }
    return NULL;
}

/* guides (the user, 2026-12-07: "have them follow other npc ... friendly npc that lead the way ... if the npc stay idle
 * for long then they can continue on their own"): every friendly AI's last real move (over 1.0) is tracked; one that
 * walked in the last 3 s and is no farther from the next way-forward point than the bot (+4) can lead. The one being
 * followed is dropped after 15 s without a move, and taken again only once it walks again. */
#define GUIDE_MAX 32
static uint32_t s_gd_unit[GUIDE_MAX];
static V3 s_gd_pos[GUIDE_MAX];
static DWORD s_gd_moved[GUIDE_MAX], s_gd_seen[GUIDE_MAX];
static uint8_t s_gd_fwd[GUIDE_MAX];      /* its last move took it nearer the way forward */
static uint32_t s_guide = 0xFFFFFFFFu;
static DWORD s_guide_t;                     /* last time it followed a guide (pauses the way-forward give-up clock) */
static uint32_t guide_find(V3 me, int my_team, uint32_t mine, V3 goal, DWORD now, V3 *at)
{
    uint32_t size, hw, data, i, best = 0xFFFFFFFFu;
    float bd = 1e9f;
    int cur_ok = 0;
    if (!pool(0x5020C8, &size, &hw, &data)) return 0xFFFFFFFFu;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, unit, obj;
        V3 p;
        int k, slot = -1, old = 0;
        float d, score;
        DWORD idle;
        if (!MEM16(e) || !MEM8(e + 9)) continue;
        unit = MEM32(e + 0x18);
        if (!(obj = object_ptr(unit)) || obj == mine) continue;
        if (teams_enemy(my_team, (int16_t)MEM16(obj + 0x138))) continue;
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f) continue;
        p = v3_at(obj + 0x30);
        for (k = 0; k < GUIDE_MAX; k++) {
            if (s_gd_unit[k] == unit && s_gd_seen[k]) { slot = k; break; }
            if (s_gd_seen[k] < s_gd_seen[old]) old = k;
        }
        if (slot < 0) { slot = old; s_gd_unit[slot] = unit; s_gd_pos[slot] = p; s_gd_moved[slot] = 0; s_gd_fwd[slot] = 0; }
        s_gd_seen[slot] = now;
        if (dist3d(p, s_gd_pos[slot]) > 1.0f) {
            s_gd_fwd[slot] = dist2d(p, goal) < dist2d(s_gd_pos[slot], goal) - 0.3f;
            s_gd_pos[slot] = p; s_gd_moved[slot] = now;
        }
        if (MEM32(obj + 0x14) != NONE_IDX) continue;            /* in a vehicle or on a turret */
        d = dist3d(p, me);
        if (d > 25.0f || fabsf(p.z - me.z) > 4.0f || !s_gd_moved[slot]) continue;
        idle = now - s_gd_moved[slot];
        if (unit == s_guide) {
            if (idle > 15000) {
                bot_log("[BOT] guide: %08X has stood still 15 s: going on my own\n", unit);
                s_guide = 0xFFFFFFFFu;
                continue;
            }
            cur_ok = 1;
        } else if (idle > 3000) continue;
        /* ahead of it and going on (2026-12-07, the user: it kept backtracking to the NPCs) */
        if (dist2d(p, goal) > dist2d(me, goal) - 1.5f || !s_gd_fwd[slot]) {
            if (unit == s_guide) { bot_log("[BOT] guide: %08X is not ahead of me any more: going on my own\n", unit); s_guide = 0xFFFFFFFFu; cur_ok = 0; }
            continue;
        }
        score = d - (unit == s_guide ? 3.0f : 0.0f);
        if (score < bd) { bd = score; best = unit; *at = p; }
    }
    if (!cur_ok && s_guide != 0xFFFFFFFFu && best != s_guide) s_guide = 0xFFFFFFFFu;   /* gone, dead or off our way */
    return best;
}

static void trail_add(V3 p)
{
    if (s_trail_n && dist3d(s_trail[s_trail_n - 1], p) < 0.6f) return;
    if (s_trail_n == TRAIL_MAX) { memmove(s_trail, s_trail + 1, sizeof s_trail[0] * (TRAIL_MAX - 1)); s_trail_n--; }
    s_trail[s_trail_n++] = p;
}
static void trail_pop(void)
{
    if (!s_trail_n) return;
    memmove(s_trail, s_trail + 1, sizeof s_trail[0] * (s_trail_n - 1));
    s_trail_n--;
}

static int16_t stick(float v) { return (int16_t)(clampf(v, -1.0f, 1.0f) * 32767.0f); }

/* the unit's current weapon object (0 when none) */
static uint32_t current_weapon(uint32_t unit, uint32_t *index)
{
    int cur = (int8_t)MEM8(unit + 0x212);
    *index = NONE_IDX;
    if (cur < 0 || cur > 3) return 0;
    *index = MEM32(unit + 0x218 + cur * 4);
    return object_ptr(*index);
}

/* rounds in a weapon: magazine 0 loaded + unloaded. An energy weapon has no magazine: its battery, 0 .. 100 (+0x184 is the
 * part used up, +0x180 the heat; 2026-12-25: a bot fired an empty plasma rifle for minutes, "rounds 0" was all it knew) */
static int energy_named(uint32_t tag);
static int weapon_rounds(uint32_t w)
{
    int r = (int16_t)MEM16(w + 0x22C) + (int16_t)MEM16(w + 0x22A);
    if (r == 0 && energy_named(MEM32(w))) {
        float used = MEMF(w + 0x184);
        r = !(used >= 0.0f) ? 100 : used >= 0.985f ? 0 : (int)((1.0f - used) * 100.0f + 0.5f);
    }
    return r;
}
/* the object header's type byte (+3); weapons are learned from the bot's own weapon */
static int object_type(uint32_t index)
{
    uint32_t size, hw, data;
    if (index == NONE_IDX || !pool(0x4ECBD0, &size, &hw, &data) || (index & 0xFFFF) >= hw) return -1;
    return MEM8(data + (index & 0xFFFF) * size + 3);
}
static DWORD s_solo_took;      /* solo: the last time it went to change a gun */
static V3 s_pick_bad_at; static DWORD s_pick_bad_t;     /* solo: a place where a gun didn't come up */
static int pick_banned(uint32_t idx, DWORD now)
{
    int i;
    for (i = 0; i < PICK_BAN_MAX; i++) if (s_pick_ban[i] == idx && now - s_pick_ban_t[i] < 60000) return 1;
    return 0;
}
static void pick_ban(uint32_t idx, DWORD now)
{
    int i, old = 0;
    for (i = 1; i < PICK_BAN_MAX; i++) if (s_pick_ban_t[i] < s_pick_ban_t[old]) old = i;
    s_pick_ban[old] = idx; s_pick_ban_t[old] = now;
}
/* the nearest weapon lying on the ground with rounds in it: `tag` NONE_IDX for any kind, else only that kind
 * (its definition, object +0); within `range` of `me` and, when `near_to` is set, within `tether` of that */
static const char *tag_name(uint32_t datum);
static int energy_named(uint32_t tag)
{
    const char *n = tag_name(tag);
    return strstr(n, "plasma_rifle") || strstr(n, "plasma_pistol") || strstr(n, "sentinel_beam") || strstr(n, "beam_rifle");
}
static int s_find_good;      /* not another plasma pistol */
static struct { uint32_t u; V3 at; DWORD t; } s_foe_seen[12];      /* solo: where they were seen last */
static float foes_by(V3 p, DWORD now)
{
    float n = 0.0f; int i;
    for (i = 0; i < 12; i++) if (s_foe_seen[i].t && now - s_foe_seen[i].t < 12000 && dist2d(s_foe_seen[i].at, p) < 8.0f) n += 1.0f;
    return n;
}
static int s_find_level;       /* only on its own floor: low on ammo, not out of it */
static uint32_t find_ground_weapon(V3 me, uint32_t tag, float range, const V3 *near_to, float tether, DWORD now, float *out_d)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float best_d = range; V3 best_at = me;
    if (s_weapon_type < 0 || !pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj, idx;
        V3 at;
        float d;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type) continue;
        obj = MEM32(e + 8);
        if (!obj || MEM32(obj + 0x14) != NONE_IDX) continue;               /* held by someone */
        if (tag != NONE_IDX && MEM32(obj) != tag) continue;
        if (s_find_good && strstr(tag_name(MEM32(obj)), "plasma_pistol")) continue;
        /* energy weapons read 0 rounds: any kind wanted (out of ammo) takes a plasma one (2026-12-06: Chief sat dry
         * with plasma rifles lying round) */
        if (weapon_rounds(obj) <= (energy_named(MEM32(obj)) ? 15 : 0)) continue;
        idx = ((uint32_t)MEM16(e) << 16) | i;
        if (pick_banned(idx, now)) continue;
        at = v3_at(obj + 0x64);
        if (fabsf(at.z - me.z) > (s_solo && ng_on() && !s_find_level ? 5.0f : 1.5f)) continue;
        if (near_to && dist2d(at, *near_to) > tether) continue;
        if (s_solo && s_pick_bad_t && now - s_pick_bad_t < 60000 && dist3d(at, s_pick_bad_at) < 0.6f) continue;
        d = dist2d(at, me);
        if (s_solo && s_mp == 0) d += 12.0f * foes_by(at, now) + (strstr(tag_name(MEM32(obj)), "plasma_pistol") ? 4.0f : 0.0f);      /* not the one at their feet with empty hands */
        if (d < best_d) { best_d = d; best = idx; best_at = at; }
    }
    if (out_d) *out_d = best == NONE_IDX ? best_d : dist2d(best_at, me);
    return best;
}

/* the leader stands on or right next to a machine (object type 7: lifts, platforms, doors) -- checked twice a
 * second. Machines' centres sit in the platform, so: within 3.5 across and 2.5 below to 1 above the leader. */
static int leader_on_machine(V3 lead, DWORD now)
{
    static DWORD t;
    static int on;
    uint32_t size, hw, data, i;
    if (now - t < 500) return on;
    t = now;
    on = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw && !on; i++) {
        uint32_t e = data + i * size, obj;
        V3 at;
        if (!MEM16(e) || MEM8(e + 3) != 7) continue;
        obj = MEM32(e + 8);
        if (!obj) continue;
        at = v3_at(obj + 0x30);
        if (dist2d(at, lead) < 3.5f && at.z > lead.z - 2.5f && at.z < lead.z + 1.0f) on = 1;
    }
    {
        static int was;
        if (on != was) { was = on; bot_log("[BOT] the other player is %s a machine (lift or door)\n", on ? "on or at" : "off"); }
    }
    return on;
}

/* a machine (type 7: lift platforms) at about floor height near point p: within 3.5 across, 2 below to 0.5 above
 * the bot's feet height `z`. Cached for 200 ms. */
static int machine_under(V3 p, float z, DWORD now)
{
    static DWORD t;
    static int r;
    uint32_t size, hw, data, i;
    if (now - t < 200) return r;
    t = now; r = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw && !r; i++) {
        uint32_t e = data + i * size, obj;
        V3 at;
        if (!MEM16(e) || MEM8(e + 3) != 7 || !(obj = MEM32(e + 8))) continue;
        at = v3_at(obj + 0x30);
        if (dist2d(at, p) < 3.5f && at.z > z - 2.0f && at.z < z + 0.5f) r = 1;
    }
    return r;
}

/* the nearest control (object type 8: buttons and panels that run lifts and doors) within r across and dz up or
 * down of p; its place in *at. (The Arbiter, 2026-12-06: the elevator down only goes when someone presses X at its
 * button.) */
static uint32_t control_near(V3 p, float r, float dz, V3 *at)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float bd = r;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        V3 c;
        float d;
        if (!MEM16(e) || MEM8(e + 3) != 8 || !(obj = MEM32(e + 8))) continue;
        c = v3_at(obj + 0x64);
        { V3 b = v3_at(obj + 0x30); if (dist3d(b, c) > 1.5f) c = b; }     /* it rides on a lift: +0x64 stays where it was built */
        if (fabsf(c.z - p.z) > dz) continue;
        d = dist2d(c, p);
        if (d < bd) { bd = d; best = ((uint32_t)MEM16(e) << 16) | i; if (at) *at = c; }
    }
    return best;
}

/* diagnostics: every control (type 8) and machine (type 7) within r of p, with both position fields and the tag
 * name (2026-12-06: the bots pressed X at "switch" E3980129 by The Arbiter's elevator and nothing moved) */
static void controls_dump(V3 p, float r)
{
    uint32_t size, hw, data, i;
    int n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && n < 60; i++) {
        uint32_t e = data + i * size, obj;
        V3 a, b;
        int t = MEM8(e + 3);
        if (!MEM16(e) || (t != 7 && t != 8) || !(obj = MEM32(e + 8))) continue;
        a = v3_at(obj + 0x64); b = v3_at(obj + 0x30);
        if (dist2d(a, p) > r && dist2d(b, p) > r) continue;
        n++;
        bot_log("[BOT] lift: near me a %s %08X %s at +64 %.1f %.1f %.1f / +30 %.1f %.1f %.1f\n", t == 8 ? "control" : "machine",
                ((uint32_t)MEM16(e) << 16) | i, tag_name(MEM32(obj)), a.x, a.y, a.z, b.x, b.y, b.z);
    }
    if (!n) bot_log("[BOT] lift: no controls or machines within %.0f\n", r);
}

/* the nearest lift platform (a machine whose tag name has "lift", "elevator" or "platform") within r across of p;
 * its current place (+0x30) in *at */
static uint32_t lift_platform(V3 p, float r, V3 *at)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float bd = r;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        const char *nm;
        V3 c;
        float d;
        if (!MEM16(e) || MEM8(e + 3) != 7 || !(obj = MEM32(e + 8))) continue;
        nm = tag_name(MEM32(obj));
        if (!nm || (!strstr(nm, "lift") && !strstr(nm, "elevator") && !strstr(nm, "platform"))) continue;
        c = v3_at(obj + 0x30);
        d = dist2d(c, p);
        if (d < bd) { bd = d; best = ((uint32_t)MEM16(e) << 16) | i; if (at) *at = c; }
    }
    return best;
}

/* someone (a player or an AI) sits in vehicle `idx` */
static int vehicle_taken(uint32_t idx)
{
    /* alone in the campaign a Scorpion with Marines on its sides is free: only seat 0 drives */
    uint32_t size, hw, data, i, o, v = s_solo ? object_ptr(idx) : 0;
    const char *vn = v ? tag_name(MEM32(v)) : NULL;
    int tank = vn && strstr(vn, "scorpion");
    static DWORD said;
    if (pool(0x4F54F4, &size, &hw, &data))
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size;
            if (MEM16(e) && (o = object_ptr(MEM32(e + 0x2C))) && MEM32(o + 0x14) == idx) return 1;
        }
    if (pool(0x5020C8, &size, &hw, &data))
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size;
            if (MEM16(e) && MEM8(e + 9) && (o = object_ptr(MEM32(e + 0x18))) && MEM32(o + 0x14) == idx) {
                if (tank && GetTickCount() - said > 5000) { said = GetTickCount(); bot_log("[BOT] tank: a rider in seat %d (%s)\n", (int16_t)MEM16(o + 0x1FC), tag_name(MEM32(o))); }
                if (!tank || (int16_t)MEM16(o + 0x1FC) == 0) return 1;
            }
        }
    return 0;
}
/* one vehicle that beat every side: banned longer each time (2, 4, then 10 min). 2026-12-09 a test PC: Needler Haystack
 * walked round the same vehicle all four sides every minute (the 60 s pick ban ran out), although that kind had let
 * it in before: this one (blocked, tipped) did not. A respawned vehicle is a new object index, so it starts over. */
#define VFAIL_MAX 16
static struct { uint32_t idx; int n; DWORD until; } s_vfail[VFAIL_MAX];
static int vfail_banned(uint32_t idx, DWORD now)
{
    int i;
    for (i = 0; i < VFAIL_MAX; i++) if (s_vfail[i].idx == idx && s_vfail[i].n && (LONG)(s_vfail[i].until - now) > 0) return 1;
    return 0;
}
static void vfail_note(uint32_t idx, DWORD now)
{
    int i, k = -1;
    DWORD ban;
    for (i = 0; i < VFAIL_MAX && k < 0; i++) if (s_vfail[i].idx == idx && s_vfail[i].n) k = i;
    if (k < 0) {   /* a free slot, else the one whose ban ended longest ago */
        k = 0;
        for (i = 1; i < VFAIL_MAX; i++) if ((LONG)(s_vfail[i].until - s_vfail[k].until) < 0) k = i;
        s_vfail[k].idx = idx; s_vfail[k].n = 0;
    }
    s_vfail[k].n++;
    ban = s_vfail[k].n >= 3 ? 600000u : 60000u << s_vfail[k].n;
    s_vfail[k].until = now + ban;
    bot_log("[BOT] own vehicle: %08X beat all four sides %d time(s): leaving it for %u min\n", idx, s_vfail[k].n, ban / 60000u);
}
/* the nearest empty vehicle within `range` (about level with `me`), skipping banned ones */
static float vval_bonus(uint32_t tag);
static int is_turret(uint32_t vobj);
/* a place where a small vehicle only got it killed: on foot there (Delta Halo's bunker before the bridge: 5 deaths of 7 sat in a stolen
 * Ghost in front of its guns). The tank is always welcome */
static int foot_zone(V3 p)
{
    if (s_solo && strstr(s_mem_map, "06b_floodzone") && p.x > 18.0f && p.x < 57.0f && p.y > -66.0f && p.y < -4.0f && p.z > -194.5f) return 1;      /* inside the dam: no way out on wheels */
    return s_solo && strstr(s_mem_map, "05a_deltaapproach") && p.x > -226.0f && p.x < -180.0f && p.y > -287.0f && p.y < -228.0f;
}
static int drive_on(void);
static uint32_t find_empty_vehicle(V3 me, float range, DWORD now, float *out_d)
{
    int fz = foot_zone(me);
    uint32_t size, hw, data, i, best = NONE_IDX;
    float best_d = range, best_s = 1e9f, dbest = range;
    if (s_vehicle_type < 0 || !pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj, idx;
        V3 at;
        float d;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_vehicle_type || !(obj = MEM32(e + 8))) continue;
        idx = ((uint32_t)MEM16(e) << 16) | i;
        at = v3_at(obj + 0x64);
        if (fabsf(at.z - me.z) > 2.0f || (d = dist2d(at, me)) >= best_d || pick_banned(idx, now) || vfail_banned(idx, now)) continue;
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f && MEMF(obj + 0xEC) != 0.0f) continue;   /* wrecked */
        if (is_turret(obj)) continue;                     /* turrets: only while there is a fight (find_turret) */
        if (fz && !strstr(tag_name(MEM32(obj)), "scorpion")) continue;
        if (drive_on()) { const char *tn = tag_name(MEM32(obj)); if (!tn || !(strstr(tn, "ghost") || strstr(tn, "warthog") || strstr(tn, "scorpion") || strstr(tn, "wraith"))) continue; }      /* a Shadow goes nowhere */
        if (MEM32(obj + 0x14) != NONE_IDX) continue;      /* a gun fixed on a vehicle (a Warthog's chaingun): part of that one */
        if (vehicle_taken(idx)) continue;                 /* the other player has it: the next best */
        if (d - vval_bonus(MEM32(obj)) >= best_s) continue;
        best_s = d - vval_bonus(MEM32(obj)); best = idx; dbest = d;
    }
    if (out_d) *out_d = best == NONE_IDX ? range : dbest;
    return best;
}

/* ---- what each kind of vehicle is worth: damage done (target shield + body, fractions) per second of firing from
 * it. Choosing a vehicle, a kind with under 20 s of firing gets a try bonus of 8 (so every kind gets tried), a known
 * one up to 30 for the best damage. Saved as "vvalue" lines and shared. 2026-12-05: neither bot took Metropolis's
 * Scorpion; the user: prioritise the tank, carry on if it is taken. ---- */
#define VVAL_MAX 16
typedef struct { uint32_t tag; float dmg, secs; } VVal;
static VVal s_vval[VVAL_MAX];
static int s_vval_n;
static VVal *vval_get(uint32_t tag, int add)
{
    int i;
    for (i = 0; i < s_vval_n; i++) if (s_vval[i].tag == tag) return &s_vval[i];
    if (!add || !tag || s_vval_n >= VVAL_MAX) return NULL;
    memset(&s_vval[s_vval_n], 0, sizeof s_vval[0]);
    s_vval[s_vval_n].tag = tag;
    return &s_vval[s_vval_n++];
}
static float guide_vehicle(uint32_t tag);
static const char *tag_name(uint32_t datum);
static float vval_bonus(uint32_t tag)
{
    VVal *v = vval_get(tag, 0);
    float best = 0;
    int i;
    if (s_mp) {
        /* multiplayer: the guide's ranking is where it starts (guide_vehicle); its own damage record takes over as
         * the seconds of firing from that kind add up (half and half at 30 s, mostly its own after a few minutes) */
        float prior = guide_vehicle(tag), learned, w;
        if (!v || v->secs <= 0.0f) return prior;
        for (i = 0; i < s_vval_n; i++) if (s_vval[i].secs >= 20.0f && s_vval[i].dmg / s_vval[i].secs > best) best = s_vval[i].dmg / s_vval[i].secs;
        learned = v->secs >= 20.0f && best > 0 ? 30.0f * (v->dmg / v->secs) / best : prior;
        w = v->secs / (v->secs + 30.0f);
        return (1.0f - w) * prior + w * learned;
    }
    /* alone in the campaign: the tank, always (its shells beat Wraiths from far off) */
    if (s_solo && tag_name(tag) && strstr(tag_name(tag), "scorpion")) return 60.0f;
    if (!v || v->secs < 20.0f) return 8.0f;
    for (i = 0; i < s_vval_n; i++) if (s_vval[i].secs >= 20.0f && s_vval[i].dmg / s_vval[i].secs > best) best = s_vval[i].dmg / s_vval[i].secs;
    return best > 0 ? 30.0f * (v->dmg / v->secs) / best : 0;
}

/* debug: why no empty vehicle was taken (the user, 2026-12-05: "they still dont prefer the tank at launch?") */
static int pick_banned(uint32_t idx, DWORD now);
static int vehicle_taken(uint32_t idx);
static int is_turret(uint32_t vobj);
static const char *tag_name(uint32_t datum);
/* a flying vehicle (a Banshee): it goes where the camera looks, up and down too (the user, 2026-12-06: the bots
 * need to enter and fly a Banshee on The Arbiter) */
static int is_flyer(uint32_t vobj)
{
    const char *n = vobj ? tag_name(MEM32(vobj)) : NULL;
    return n && strstr(n, "banshee") != NULL;
}
/* the look pitch that flies from `from` toward `to` (aimed a little above it: clearance over floors and rails) */
static float fly_pitch(V3 from, V3 to, float above)
{
    float d = dist2d(from, to), p = atan2f(to.z + above - from.z, d > 0.5f ? d : 0.5f);
    return p > 0.75f ? 0.75f : p < -0.75f ? -0.75f : p;
}
static void vehicle_why(V3 me, float range, DWORD now)
{
    uint32_t size, hw, data, i;
    int n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && n < 6; i++) {
        uint32_t e = data + i * size, obj, idx;
        V3 at;
        float d;
        if (!MEM16(e) || MEM8(e + 3) != 1 || !(obj = MEM32(e + 8))) continue;
        idx = ((uint32_t)MEM16(e) << 16) | i;
        at = v3_at(obj + 0x64);
        if ((d = dist2d(at, me)) >= range) continue;
        n++;
        bot_log("[BOT] vehicle check: %08X %.1f away (height %+.1f): %s\n", MEM32(obj), d, at.z - me.z,
                (int)MEM8(e + 3) != s_vehicle_type ? "not the vehicle type" : fabsf(at.z - me.z) > 2.0f ? "not level with me" :
                pick_banned(idx, now) ? "banned (failed before)" :
                (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f && MEMF(obj + 0xEC) != 0.0f) ? "wrecked" :
                is_turret(obj) ? "taken for a turret" : vehicle_taken(idx) ? "someone is in it" : "free (should be taken)");
    }
    if (!n) bot_log("[BOT] vehicle check: none within %.0f\n", range);
}

/* a level built round vehicles (Metropolis: tanks on the bridge, Ghosts): the bot prefers a vehicle to walking */
static char s_mem_map[64];
static int flood_drive(void) { return strstr(s_mem_map, "06b_floodzone") != NULL; }      /* Quarantine Zone: a long drive past a Flood that never ends */
static int s_ng_tank;
static int drive_on(void) { return s_solo && ((MEM16(0x474C24) >= 1 && strstr(s_mem_map, "03a_oldmombasa")) || (MEM16(0x474C24) == 0 && !s_ng_tank && strstr(s_mem_map, "03b_newmombasa") /* its bridge and tunnel; a tank fights its way (no death that way) */)); }      /* Outskirts' beach and last tunnel: by its script nobody there has to die, driving to the end is enough */
static int cliffs_out(void) { return s_solo && MEM16(0x474C24) == 0 && strstr(s_mem_map, "08a_deltacliffs") != NULL; }      /* Uprising's canyons: made for Ghosts */
static int vehicle_level(void) { return strstr(s_mem_map, "03b_newmombasa") != NULL || flood_drive() || cliffs_out() || drive_on(); }

/* ---- the user's strategy guide (2026-12-08, "Halo 2 Multiplayer Map Strategy Guide"; the user: "use this guide to
 * help the bots in multiplayer but still them grow and learn on their own"). What the guide says is where each bot
 * starts; its own results this match and its saved memory take over as they come in:
 *   vehicles   the guide's ranking (Scorpion, Banshee, Wraith, Ghost, Spectre; "never drive solo in a Warthog") is
 *              the first value of each kind; its damage per second of firing replaces it (vval_bonus)
 *   big maps   "When to take a vehicle: Coagulation, Containment, Waterworks, Headlong, Zanzibar, Terminal": it walks
 *              farther for one there; a match where vehicles keep getting it killed shrinks that (guide_veh_range)
 *   turrets    "a defensive tool for a short window, not a place to live": short stays, off when the shields break,
 *              off when a sniper, rockets or a tank shows up; "Turrets are a trap" on Foundation (and tight Lockout,
 *              Warlock, Backwash): fewer and shorter tries there; a spot that worked before earns longer stays
 *   leaving    "Shields are down and the vehicle is smoking: bail out"; "rockets aimed at you": out (guide_bail) ---- */
static int guide_map_in(const char *const *list)
{
    int i;
    for (i = 0; list[i]; i++) if (strstr(s_mem_map, list[i])) return 1;
    return 0;
}
/* the game's own map names: Terminal is "triplicate", Relic "dune", Sanctuary "deltatap", Tombstone "highplains2",
 * Desolation "derelict" */
static const char *const s_guide_big[] = { "coagulation", "containment", "waterworks", "headlong", "zanzibar", "triplicate", NULL };
static const char *const s_guide_turret_trap[] = { "foundation", "lockout", "warlock", "backwash", NULL };
static float guide_vehicle(uint32_t tag)
{
    const char *n = tag_name(tag);
    if (!n) return 8.0f;
    if (strstr(n, "scorpion")) return 30.0f;   /* "Everything in the open" */
    if (strstr(n, "banshee")) return 28.0f;    /* "Air superiority ... the most important pickup after the snipers" (Ascension) */
    if (strstr(n, "wraith")) return 26.0f;
    if (strstr(n, "ghost")) return 20.0f;      /* "Fast flanking ... harassment" */
    if (strstr(n, "spectre")) return 14.0f;
    if (strstr(n, "warthog")) return 4.0f;     /* "Never drive it without a gunner": a lone driver has no gun */
    return 8.0f;
}
/* this match: vehicles it could not walk to in a straight line from where it set off (a wall or a drop between) */
#define NOWAY_MAX 24
static V3 s_noway_from[NOWAY_MAX], s_noway_veh[NOWAY_MAX];
static int s_noway_n, s_noway_next;
static uint32_t s_nodoor_idx; static DWORD s_nodoor_t;     /* multiplayer: tried a vehicle without ever reaching its door */
static V3 s_drive_from;
static float s_drive_best_d;
static DWORD s_drive_best_t;
static void noway_add(V3 from, V3 veh)
{
    int i = s_noway_n < NOWAY_MAX ? s_noway_n++ : (s_noway_next++ % NOWAY_MAX);
    s_noway_from[i] = from; s_noway_veh[i] = veh;
}
static int noway_has(V3 from, V3 veh)
{
    int i;
    for (i = 0; i < s_noway_n; i++)
        if (dist2d(s_noway_from[i], from) < 8.0f && fabsf(s_noway_from[i].z - from.z) < 2.5f && dist2d(s_noway_veh[i], veh) < 3.0f) return 1;
    return 0;
}
/* this match: kills and deaths in vehicles (a run of deaths in them and it walks less far for one) */
static int s_veh_kills, s_veh_deaths;
static DWORD s_in_veh_t;
static float guide_veh_range(int enemy_far)
{
    float r = guide_map_in(s_guide_big) ? 45.0f : 25.0f;
    if (enemy_far) r = guide_map_in(s_guide_big) ? 20.0f : 12.0f;
    if (s_veh_deaths >= s_veh_kills + 2) r *= 0.5f;       /* "vehicles aren't working for me here" */
    else if (s_veh_kills >= s_veh_deaths + 3) r *= 1.3f;  /* they are */
    return r;
}
/* what an enemy in view carries that the guide says ends a turret stay or a vehicle ride: "Snipers are alive",
 * "Rockets or tanks are on the field". NULL: nothing of that. Only for an enemy it can see (its weapon is in view). */
static const char *guide_heavy(uint32_t enemy_obj)
{
    uint32_t wi, w, v;
    const char *n;
    if (!enemy_obj) return NULL;
    if ((w = current_weapon(enemy_obj, &wi)) && (n = tag_name(MEM32(w)))) {
        if (strstr(n, "sniper_rifle") || strstr(n, "beam_rifle")) return "a sniper";
        if (strstr(n, "rocket_launcher") || strstr(n, "flak_cannon")) return "rockets";
    }
    v = MEM32(enemy_obj + 0x14);
    if (v != NONE_IDX && object_ptr(v)) {
        uint32_t up = MEM32(object_ptr(v) + 0x14);
        if (up != NONE_IDX && object_ptr(up)) v = up;
        if ((n = tag_name(MEM32(object_ptr(v)))) && (strstr(n, "scorpion") || strstr(n, "wraith"))) return "a tank";
    }
    return NULL;
}

/* ---- enemy kinds (2026-12-06, from the user's Outskirts walkthroughs: snipers first, keep off Hunters and swords,
 * get away from grenades). Names come from the level's map file: header +0x2C0 holds the tag-name count, the name
 * data offset, its size and the offset of the index (one offset per tag); a tag datum's low 16 bits index it.
 * Checked on 03a: F0D80F62 elite, F46112EA grunt, F72A14DC jackal, FC871A3F bugger. ---- */
static char *s_tn_buf;
static uint32_t *s_tn_idx, s_tn_n, s_tn_size;
static char s_tn_map[64];
static void tn_load(void)
{
    char exe[MAX_PATH], path[MAX_PATH], *slash;
    FILE *f = NULL;
    uint32_t h[4];
    int i;
    if (!strcmp(s_tn_map, s_mem_map)) return;
    snprintf(s_tn_map, sizeof s_tn_map, "%s", s_mem_map);
    free(s_tn_buf); free(s_tn_idx); s_tn_buf = NULL; s_tn_idx = NULL; s_tn_n = s_tn_size = 0;
    if (!s_mem_map[0]) return;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    for (i = 0; i < 2 && !f; i++) {
        snprintf(path, sizeof path, "%s%s\\maps\\%s.map", exe, i ? "game" : "game_files", s_mem_map);
        f = fopen(path, "rb");
    }
    /* Map Pack maps: data\TDATA\4d530064\$c\4d5300640000000N\<name>.map (2026-12-08: Sanctuary's turrets were taken
     * for vehicles with no names read) */
    /* ...and Uplift and District in ...000000A0 (2026-12-23: no names there, so no flag was ever recognised) */
    for (i = 1; i <= 17 && !f; i++) {
        snprintf(path, sizeof path, "%s%s\\TDATA\\4d530064\\$c\\4d530064%08x\\%s.map", exe, h2_data_name(), i == 17 ? 0xA0 : i, s_mem_map);
        f = fopen(path, "rb");
    }
    if (!f) { bot_log("[BOT] enemy kinds: no map file found for %s (every enemy counts as one kind)\n", s_mem_map); return; }
    if (fseek(f, 0x2C0, SEEK_SET) == 0 && fread(h, 4, 4, f) == 4 && h[0] && h[0] < 100000 && h[2] && h[2] < (32u << 20)) {
        s_tn_buf = (char *)malloc(h[2] + 1);
        s_tn_idx = (uint32_t *)malloc(h[0] * 4);
        if (s_tn_buf && s_tn_idx && fseek(f, (long)h[1], SEEK_SET) == 0 && fread(s_tn_buf, 1, h[2], f) == h[2] &&
            fseek(f, (long)h[3], SEEK_SET) == 0 && fread(s_tn_idx, 4, h[0], f) == h[0]) {
            s_tn_buf[h[2]] = 0; s_tn_n = h[0]; s_tn_size = h[2];
        } else { free(s_tn_buf); free(s_tn_idx); s_tn_buf = NULL; s_tn_idx = NULL; }
    }
    fclose(f);
    bot_log("[BOT] enemy kinds: %u tag names read from %s\n", s_tn_n, path);
}
static const char *tag_name(uint32_t datum)
{
    uint32_t i = datum & 0xFFFF;
    tn_load();
    if (!s_tn_n || datum == NONE_IDX || i >= s_tn_n || s_tn_idx[i] >= s_tn_size) return "";
    return s_tn_buf + s_tn_idx[i];
}
enum { EK_OTHER, EK_GRUNT, EK_JACKAL, EK_SNIPER, EK_ELITE, EK_SWORD, EK_HUNTER, EK_DRONE, EK_BRUTE, EK_FLOOD, EK_SENTINEL,
       EK_WRAITH, EK_GHOST, EK_BANSHEE, EK_GUNNER, EK_N };
static const char *s_ek_names[EK_N] = { "enemy", "grunt", "jackal", "jackal sniper", "elite", "sword elite", "hunter",
                                        "drone", "brute", "flood", "sentinel", "wraith", "ghost", "banshee",
                                        "heavy gunner" };
/* the bot can hurt armour: in a vehicle (a tank, a gun) or holding a rocket launcher (set every decision) */
static int s_heavy;
static int enemy_kind(uint32_t obj)
{
    uint32_t wi, wo;
    const char *n, *w;
    if (!obj) return EK_OTHER;
    n = tag_name(MEM32(obj));
    if (s_solo && strstr(n, "infection")) return EK_OTHER;      /* a creature: no weapon, no seat to look at */
    wo = current_weapon(obj, &wi);
    w = wo ? tag_name(MEM32(wo)) : "";
    /* driving an enemy vehicle (Metropolis walkthrough: the Wraith first, every Ghost fully destroyed, then Banshees) */
    if (MEM32(obj + 0x14) != NONE_IDX && (int16_t)MEM16(obj + 0x1FC) >= 0) {
        uint32_t vo = object_ptr(MEM32(obj + 0x14));
        const char *vn = vo ? tag_name(MEM32(vo)) : "";
        if (strstr(vn, "wraith")) return EK_WRAITH;
        if (strstr(vn, "ghost")) return EK_GHOST;
        if (strstr(vn, "banshee")) return EK_BANSHEE;
        /* The Arbiter walkthrough (2026-12-06): Grunts on turrets and plasma cannons do the most harm to the team */
        if (strstr(vn, "turret") || strstr(vn, "shade") || strstr(vn, "plasma_cannon")) return EK_GUNNER;
    }
    if (s_solo && strstr(n, "flood")) return EK_FLOOD;      /* whatever it carries: no weak head, and it comes close (2026-12-26 Quarantine Zone: fought as a "sword elite" and a "heavy gunner") */
    /* a fuel rod gun (flak_cannon) in any hands: the walkthrough's "kill the nearest one quickly" */
    if (strstr(w, "flak_cannon") || strstr(w, "rocket_launcher")) return EK_GUNNER;
    if (strstr(n, "wraith\\turrets")) return EK_WRAITH;      /* a Wraith's own gun: armour, not a soldier */
    if (strstr(n, "characters\\hunter")) return EK_HUNTER;
    if (strstr(w, "beam_rifle") || strstr(w, "sniper_rifle")) return EK_SNIPER;   /* a sniper of any race */
    if (strstr(w, "energy_blade")) return EK_SWORD;
    if (strstr(n, "characters\\grunt")) return EK_GRUNT;
    if (strstr(n, "characters\\jackal")) return EK_JACKAL;
    if (strstr(n, "characters\\elite")) return EK_ELITE;
    if (s_solo && strstr(n, "characters\\heretic_grunt")) return EK_GRUNT;
    if (s_solo && strstr(n, "characters\\heretic\\")) return EK_ELITE;      /* The Arbiter, Oracle: they counted as nothing special (2026-12-28) */
    if (strstr(n, "characters\\bugger")) return EK_DRONE;
    if (strstr(n, "characters\\brute")) return EK_BRUTE;
    if (strstr(n, "flood")) return EK_FLOOD;
    if (strstr(n, "sentinel")) return EK_SENTINEL;
    return EK_OTHER;
}
/* how much nearer (in units) a kind counts when picking the target: snipers kill in two hits, so first; a sword
 * Elite before it closes in; Hunters last while anything else is about (fight them from range) */
static float ek_bonus(int k, float d)
{
    switch (k) {
    case EK_SNIPER: return 20.0f;
    case EK_SWORD: return d < 12.0f ? 6.0f : 0.0f;
    case EK_HUNTER: return -6.0f;
    /* armour: first when the bot can hurt it (tank shells, rockets), else after the infantry (rifle rounds bounce) */
    case EK_WRAITH: return s_heavy ? 15.0f : -4.0f;
    case EK_GHOST: return s_heavy ? 8.0f : 2.0f;     /* a Ghost left alive keeps firing (the walkthrough) */
    case EK_BANSHEE: return s_heavy ? 5.0f : 0.0f;
    case EK_GUNNER: return 10.0f;
    /* The Arbiter (04a): the heretic Grunts' Needlers are more of a threat than the Elites, so the Grunts first;
     * a Sentinel fires on the team and falls to a few rounds */
    case EK_GRUNT: return strstr(s_mem_map, "04a_gasgiant") ? 4.0f : 0.0f;
    case EK_SENTINEL: return 2.0f;
    /* Cairo Station (01b, walkthrough 2026-12-06): focus the Elites first, the Grunts go down easily; the Drones
     * swarm the lift shaft with plasma pistols */
    case EK_ELITE: return strstr(s_mem_map, "01b_spacestation") ? 3.0f : 0.0f;
    case EK_DRONE: return strstr(s_mem_map, "01b_spacestation") ? 2.0f : 0.0f;
    default: return 0.0f;
    }
}

/* campaign: whose shields are down is shot until it is dead (the last two Elites of the Mausoleum's bridge had theirs
 * down to nothing a dozen times and got them back each time while he shot at another); a Hunter far off is no use shooting */
static float weak_bonus(const Enemy *e)
{
    static uint32_t u[8]; static float top[8]; static int ui;
    int k = enemy_kind(e->obj), i; float sh = MEMF(e->obj + 0xF0), body = MEMF(e->obj + 0xEC);
    if (s_maus_rod && (k == EK_ELITE || k == EK_SWORD || k == EK_GUNNER) && e->los == 1 && e->d > 6.0f) return 14.0f;      /* rods for the Elites, who stand close together */
    if (k == EK_HUNTER) return e->d > 9.0f ? -14.0f : 0.0f;
    if (k != EK_ELITE && k != EK_SWORD && k != EK_BRUTE && k != EK_GUNNER) return 0.0f;
    for (i = 0; i < 8 && u[i] != e->unit; i++) ;
    if (i == 8) { i = ui; ui = (ui + 1) % 8; u[i] = e->unit; top[i] = 0.0f; }
    if (sh > top[i]) top[i] = sh;
    if (e->los != 1 || top[i] < 0.5f) return body < 0.5f ? 4.0f : 0.0f;
    return (1.0f - (sh < 1.0f ? sh : 1.0f)) * 9.0f + (1.0f - body) * 3.0f;
}

/* grenade dodge: a live grenade (a projectile, type 5, named ...\grenade\...) on the ground or coming its way within
 * 5: walk straight away from it. Not its own just-thrown one flying off. */
static DWORD s_dodge_log;
static uint32_t s_dodge_id = 0xFFFFFFFFu;
static int grenade_near(V3 me, DWORD now, V3 *away)
{
    uint32_t size, hw, data, i, best_id = 0xFFFFFFFFu;
    float best = 5.0f;
    V3 bat = { 0 };
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        V3 at, v;
        float d, sp;
        if (!MEM16(e) || MEM8(e + 3) != 5 || !(obj = MEM32(e + 8))) continue;
        at = v3_at(obj + 0x64);
        if (fabsf(at.z - me.z) > 3.0f || (d = dist2d(at, me)) >= best) continue;
        if (!strstr(tag_name(MEM32(obj)), "\\grenade\\")) continue;
        v = v3_at(obj + 0x88);
        sp = sqrtf(v.x * v.x + v.y * v.y);
        if (sp > 0.15f && v.x * (me.x - at.x) + v.y * (me.y - at.y) < 0) continue;   /* flying away */
        best = d; bat = at; best_id = ((uint32_t)MEM16(e) << 16) | i;
    }
    if (best_id == 0xFFFFFFFFu) return 0;
    away->x = me.x - bat.x; away->y = me.y - bat.y; away->z = 0;
    if (away->x * away->x + away->y * away->y < 0.01f) { away->x = 1; away->y = 0; }
    if (best_id != s_dodge_id || now - s_dodge_log > 3000) {
        s_dodge_id = best_id; s_dodge_log = now;
        bot_log("[BOT] grenade %.1f away at %.1f %.1f: getting away from it\n", best, bat.x, bat.y);
    }
    return 1;
}

static int is_turret(uint32_t vobj);
static int turret_score(V3 p);

/* the nearest vehicle an enemy sits in within `range` (about level with `me`), skipping banned ones */
static uint32_t find_enemy_vehicle(V3 me, int my_team, float range, DWORD now, float *out_d)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float best_d = range;
    if (s_vehicle_type < 0 || !pool(0x5020C8, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, unit, obj, v, vo;
        V3 at;
        float d;
        if (!MEM16(e) || !MEM8(e + 9)) continue;
        unit = MEM32(e + 0x18);
        if (!(obj = object_ptr(unit)) || !teams_enemy(my_team, (int16_t)MEM16(obj + 0x138))) continue;
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f) continue;
        v = MEM32(obj + 0x14);
        if (v == NONE_IDX || (int16_t)MEM16(obj + 0x1FC) < 0 || !(vo = object_ptr(v)) || object_type(v) != s_vehicle_type) continue;
        at = v3_at(vo + 0x64);
        if (fabsf(at.z - me.z) > 2.0f || (d = dist2d(at, me)) >= best_d || pick_banned(v, now)) continue;
        if (MEMF(vo + 0xEC) <= 0.0f && MEMF(vo + 0xF0) <= 0.0f && MEMF(vo + 0xEC) != 0.0f) continue;   /* wrecked */
        best_d = d; best = v;
    }
    if (out_d) *out_d = best_d;
    return best;
}

/* where a seated unit sits in its vehicle: 2 = behind the middle (a Warthog's gun), 1 = front left (the driver),
 * 0 = front right (the passenger). From the unit's world position (+0x30) against the vehicle's facing. */
static int s_bus_try;
static int seat_role(uint32_t unit_obj, uint32_t vobj, float *out_f, float *out_l)
{
    V3 vp = v3_at(vobj + 0x64), vf = v3_at(vobj + 0x70), up = v3_at(unit_obj + 0x30);
    float rx = up.x - vp.x, ry = up.y - vp.y, f = rx * vf.x + ry * vf.y, l = rx * -vf.y + ry * vf.x;
    if (out_f) *out_f = f;
    if (out_l) *out_l = l;
    return f < -0.5f ? 2 : l > 0.1f ? 1 : 0;
}
/* the vehicle a seat object belongs to: a Warthog's gun is its own object (a turret) attached to the Warthog, so the
 * gunner's +0x14 is the turret, not the Warthog. 2026-12-05 auto83: the bot drove nothing with the other player on
 * the gun because their vehicle never matched its own. */
static uint32_t root_vehicle(uint32_t idx)
{
    int d;
    for (d = 0; d < 4 && idx != NONE_IDX; d++) {
        uint32_t o = object_ptr(idx), up;
        if (!o) break;
        up = MEM32(o + 0x14);
        if (up == NONE_IDX || !object_ptr(up)) break;
        idx = up;
    }
    return idx;
}
/* units other than `except` (players and AIs) seated in vehicle `idx` */
static int vehicle_others(uint32_t idx, uint32_t except)
{
    uint32_t size, hw, data, i, o, u;
    int n = 0;
    if (pool(0x4F54F4, &size, &hw, &data))
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size;
            if (MEM16(e) && (u = MEM32(e + 0x2C)) != except && (o = object_ptr(u)) && MEM32(o + 0x14) == idx) n++;
        }
    if (pool(0x5020C8, &size, &hw, &data))
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size;
            if (MEM16(e) && MEM8(e + 9) && (u = MEM32(e + 0x18)) != except && (o = object_ptr(u)) && MEM32(o + 0x14) == idx) n++;
        }
    return n;
}

/* the nearest empty fixed turret within `range` (about level with `me`) whose spot has not gone badly before */
static uint32_t find_turret(V3 me, float range, DWORD now, float *out_d)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float best_d = range;
    if (s_vehicle_type < 0 || !pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj, idx;
        V3 at;
        float d;
        const char *nm;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_vehicle_type || !(obj = MEM32(e + 8)) || !is_turret(obj)) continue;
        if (MEM32(obj + 0x14) != NONE_IDX) continue;      /* a gun on a vehicle */
        idx = ((uint32_t)MEM16(e) << 16) | i;
        at = v3_at(obj + 0x64);
        if (fabsf(at.z - me.z) > 2.0f || (d = dist2d(at, me)) >= best_d || pick_banned(idx, now)) continue;
        if (s_mp && (nm = tag_name(MEM32(obj))) && strstr(nm, "plasma_cannon")) continue;      /* its seat wants an animation (c_turret_mp_d) no player body has: 0 of 60 tries */
        if (s_mp && (at.z - me.z > 1.2f || at.z - me.z < -0.8f)) continue;   /* multiplayer: on its own floor (2026-12-08 Sanctuary: tried from under the platform, 1.7 below) */
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f && MEMF(obj + 0xEC) != 0.0f) continue;
        if (vehicle_taken(idx) || turret_score(at) <= -2) continue;
        best_d = d; best = idx;
    }
    if (out_d) *out_d = best_d;
    return best;
}

/* a vehicle on its side or upside down: its up vector (+0x7C) points less than ~70 degrees from straight up */
static int vehicle_overturned(uint32_t obj)
{
    return obj && MEMF(obj + 0x7C + 8) < 0.35f;
}

/* the vehicle it drives lies on its side or roof: 1.5 s of that and it gets out (the flip code can turn it back
 * over from outside). 2026-12-05 Captain sat in an upside-down Warthog at the end of the bridge, "unsticking". */
static DWORD s_upside_t;
static int upside_exit(uint32_t vobj, DWORD now, DWORD *exit_until)
{
    if (!vehicle_overturned(vobj)) { s_upside_t = 0; return 0; }
    if (!s_upside_t) s_upside_t = now;
    if (now - s_upside_t > 1500 && now > *exit_until + 3000) {
        *exit_until = now + 900;
        bot_log("[BOT] driving: the vehicle is on its roof: getting out\n");
    }
    return 1;
}

/* the nearest overturned, unwrecked, unused vehicle within `range` (about level with `me`) */
static uint32_t find_overturned_vehicle(V3 me, float range, DWORD now, float *out_d)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float best_d = range;
    if (s_vehicle_type < 0 || !pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj, idx;
        V3 at;
        float d;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_vehicle_type || !(obj = MEM32(e + 8))) continue;
        if (!vehicle_overturned(obj)) continue;
        idx = ((uint32_t)MEM16(e) << 16) | i;
        at = v3_at(obj + 0x64);
        if (fabsf(at.z - me.z) > 2.5f || (d = dist2d(at, me)) >= best_d || pick_banned(idx, now)) continue;
        if (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f && MEMF(obj + 0xEC) != 0.0f) continue;   /* wrecked */
        if (vehicle_taken(idx)) continue;
        best_d = d; best = idx;
    }
    if (out_d) *out_d = best_d;
    return best;
}

/* ---- per-map memory: data\\bot_memory\\<map>.txt keeps what went wrong where, run after run ----
 * Spots: where it got stuck, where it fell off something the other player did not go down, where it died. Each
 * repeat on a spot counts it up. The bot steers round stuck spots (seen twice) and fall spots, and is more careful
 * near spots where it died twice. Each finished run (3+ minutes on the map) also tunes its caution for that map:
 * many deaths per minute -> pushes later and takes cover earlier; none -> a little bolder. A readable text file. */
#define MEM_SPOTS 512
enum { SPOT_STUCK, SPOT_FALL, SPOT_DEATH, SPOT_COVER, SPOT_ENEMY, SPOT_TURRET, SPOT_TGOOD, SPOT_TBAD, SPOT_VSTUCK, SPOT_AMMO, SPOT_HSEEN, SPOT_HKILL, SPOT_TSETUP, SPOT_TALONE, SPOT_BALLHOLD, SPOT_KINDS };
static const char *s_spot_names[SPOT_KINDS] = { "stuck", "fall", "death", "cover", "enemy", "turret", "turret_good", "turret_bad", "vstuck", "ammo", "human", "human_kill", "team_setup", "team_alone", "ball_hold" };
/* human / human_kill (deathmatch): where human players are seen, and where a human stood when it killed a bot */
/* esc (stuck spots): the unstick move that got it out last time (0 jump forward, 1 right, 2 left, 3 back up), -1 none;
 * vstuck (a vehicle stuck on debris): the side it got round on (0 left, 1 right), -1 none */
typedef struct { float x, y, z; int kind, count, esc; } Spot;
static Spot s_spots[MEM_SPOTS];
static int s_spot_n, s_mem_dirty, s_mem_on;
/* s_mem_map: declared above vehicle_level() */
static int s_mem_runs, s_mem_deaths, s_mem_falls, s_mem_stucks;
static float s_mem_minutes, s_adapt_push, s_adapt_cover;
static int fight_learns(void);   /* 0: a fixed bot difficulty: what it knows about fighting is used, not changed (below) */
static int s_run_deaths, s_run_falls, s_run_stucks;
static DWORD s_run_t0, s_mem_saved_t;
/* the bots' built-in names (a bot profile gets one when data\\bot_names.txt has none left); also how a bot tells
 * another machine's bot from a human. A dedicated server's own player, when it is a bot, gets one of them too
 * (h2_server.c, host=bot); "Halo 2 Server" is the server's default name, which a joining server's own
 * player has. */
static const char *const s_bot_builtin[] = { "Spartan-042", "ODST Raven", "Sgt Hornet", "Plasma Kid", "Covie Hunter", "Warthog Joe",
                                             "Noble Wolf", "Lance Cpl Rook", "Blue Leader", "Shock Trooper", "Spartan-219", "Red Spartan",
                                             "Grunt Slayer", "Pelican Pilot", "Halo Jumper", "Sgt Banshee" };
#define BOT_BUILTIN_N ((int)(sizeof s_bot_builtin / sizeof s_bot_builtin[0]))
#if BOT_PAD == 0
/* for the dedicated server's own player when it is a bot (h2_server.c); NULL past the last */
const char *h2_bot_builtin_name(int i)
{
    return i >= 0 && i < BOT_BUILTIN_N ? s_bot_builtin[i] : NULL;
}
#endif
static int s_vh_humans;   /* deathmatch: human players in this match (see "the challenge for humans") */
/* the challenge data in the map file (wrec, wspot, bot lines), defined with the weapons */
static void chal_write(FILE *f);
static int chal_line(const char *line, int merge);
static void chal_map_reset(void);
static void chal_match_end(DWORD now, const char *why);
static void wk_reset(DWORD now);
/* what this run taught it (the end-of-run report) */
static int s_run_nodes, s_run_edges, s_run_escapes, s_run_covers, s_run_enemies, s_run_routes, s_run_edge_fails;
/* the last runs on this map (minutes, deaths, stucks, falls), to show whether it gets better */
#define MEM_HIST 20
typedef struct { int run; float minutes; int deaths, stucks, falls; } Hist;
static Hist s_hist[MEM_HIST];
static int s_hist_n;
#define LEARN_ON (SET(S_LEARN) != 0)

/* ---- vehicle seats: which side of each kind of vehicle (tag) got it in, per job: 0 = its own vehicle (the
 * driver's seat), 1 = the gun of the leader's vehicle, 2 = the driver's seat of the leader's vehicle (they are on
 * the gun). Sides: 0 left, 1 right, 2 front, 3 back. Tries go best side first (ok twice, fails once, then the
 * usual order); saved with the map memory ("vside" lines). ---- */
#define VSIDE_MAX 48
typedef struct { uint32_t tag; int job; uint16_t ok[4], fail[4]; } VSide;
static VSide s_vside[VSIDE_MAX];
static int s_vside_n;
static const char *s_side_names[4] = { "left", "right", "front", "back" };
static VSide *vside_get(uint32_t tag, int job, int add)
{
    int i;
    for (i = 0; i < s_vside_n; i++) if (s_vside[i].tag == tag && s_vside[i].job == job) return &s_vside[i];
    if (!add || s_vside_n >= VSIDE_MAX) return NULL;
    memset(&s_vside[s_vside_n], 0, sizeof s_vside[0]);
    s_vside[s_vside_n].tag = tag; s_vside[s_vside_n].job = job;
    return &s_vside[s_vside_n++];
}
/* sides the user told the bot to board a kind from (memory "vtold <tag> <mask>", bit 0 left, 1 right, 2 front,
 * 3 back; bit 4: at the middle of the side): those go first whatever the tries learned. 2026-12-05, the user: "to enter the scorpion is from the sides" */
static struct { uint32_t tag, mask; } s_vtold[16];
static int s_vtold_n;
static uint32_t vtold_mask(uint32_t tag) { int i; for (i = 0; i < s_vtold_n; i++) if (s_vtold[i].tag == tag) return s_vtold[i].mask; return 0; }
static void vtold_set(uint32_t tag, uint32_t mask)
{
    int i;
    for (i = 0; i < s_vtold_n; i++) if (s_vtold[i].tag == tag) { s_vtold[i].mask = mask; return; }
    if (s_vtold_n < 16) { s_vtold[s_vtold_n].tag = tag; s_vtold[s_vtold_n].mask = mask; s_vtold_n++; }
}
/* the side for try `n` (0-based) */
static int vside_pick(uint32_t tag, int job, int n, const int dflt[4])
{
    VSide *v = vside_get(tag, job, 0);
    int order[4], i, j;
    uint32_t told = vtold_mask(tag) & 15u;
    for (i = 0; i < 4; i++) order[i] = dflt[i];
    if (v)
        for (i = 1; i < 4; i++) {          /* stable: equal scores keep the usual order */
            int t = order[i], st = v->ok[t] * 2 - v->fail[t];
            for (j = i; j > 0 && v->ok[order[j - 1]] * 2 - v->fail[order[j - 1]] < st; j--) order[j] = order[j - 1];
            order[j] = t;
        }
    if (told) {   /* told sides first (in the learned order), the rest after */
        int o2[4], k = 0;
        for (i = 0; i < 4; i++) if (told & (1u << order[i])) o2[k++] = order[i];
        for (i = 0; i < 4; i++) if (!(told & (1u << order[i]))) o2[k++] = order[i];
        for (i = 0; i < 4; i++) order[i] = o2[i];
        k = ((told & 1) != 0) + ((told & 2) != 0) + ((told & 4) != 0) + ((told & 8) != 0);
        if (k) n %= k;   /* keep trying the told sides */
    }
    return order[n & 3];
}
static void vside_note(uint32_t tag, int job, int side, int ok)
{
    VSide *v;
    if (!LEARN_ON || side < 0 || side > 3 || !(v = vside_get(tag, job, 1))) return;
    if (ok) { if (v->ok[side] < 60000) v->ok[side]++; } else if (v->fail[side] < 60000) v->fail[side]++;
    s_mem_dirty = 1;
    bot_log("[BOT] memory: vehicle %08X %s from the %s: %s (%d in, %d not)\n", tag, job == 0 ? "own seat" : job == 1 ? "gun" : "driver's seat",
            s_side_names[side], ok ? "got in" : "no", v->ok[side], v->fail[side]);
}
/* where to stand for a side: 1.7 out at the sides (a little ahead of the middle), 2.0 out front or back */
/* ---- a seat's trigger: does firing from it do anything? A Warthog driver's right trigger is the horn. Kept as
 * vside lines with job VSIDE_FIRE: ok[role] = firing hurt the target, fail[role] = 3 s of firing on target did
 * nothing. Learned only alone in the vehicle (a gunner's hits would count). 2026-12-05: Captain honked at enemies. */
#define VSIDE_FIRE 9
static uint32_t s_ft_tag, s_ft_obj;
static int s_ft_role = -1;
static DWORD s_ft_ms, s_ft_last;
static float s_ft_hp;
static int seat_nogun(uint32_t tag, int role)
{
    const char *nm = tag_name(tag);
    if (nm && (strstr(nm, "vehicles\\ghost") || strstr(nm, "vehicles\\banshee"))) return 0;      /* one seat, and it has the guns: a few misses do not change that (Uprising 2026-12-27: a Ghost never fired again) */
    VSide *v = vside_get(tag, VSIDE_FIRE, 0);
    /* a seat that ever hurt anything has a gun: misses (a tank's slow shells at a moving target) do not undo that
     * (2026-12-05 auto72: the Scorpion's driver stopped firing after 3 hits and 4 misses) */
    return v && role >= 0 && role < 4 && v->fail[role] >= 2 && v->ok[role] == 0;
}
static void fire_trial(uint32_t tag, int role, uint32_t tobj, int alone, DWORD now)
{
    float hp = MEMF(tobj + 0xF0) + MEMF(tobj + 0xEC);
    VSide *v;
    if (role < 0 || role > 3) return;
    if (tag != s_ft_tag || role != s_ft_role) { s_ft_tag = tag; s_ft_role = role; s_ft_ms = 0; s_ft_obj = 0; s_ft_last = 0; }
    if (!alone) { s_ft_last = 0; return; }
    if (tobj != s_ft_obj) { s_ft_obj = tobj; s_ft_hp = hp; s_ft_last = now; return; }
    if (hp < s_ft_hp - 0.02f) {
        if ((v = vside_get(tag, VSIDE_FIRE, 1)) != NULL && v->ok[role] < 60000) {
            v->ok[role]++; s_mem_dirty = 1;
            if (v->ok[role] <= 3) bot_log("[BOT] memory: vehicle %08X seat %d: firing hurts (%d hit, %d nothing)\n", tag, role, v->ok[role], v->fail[role]);
        }
        s_ft_ms = 0; s_ft_hp = hp; s_ft_last = now;
        return;
    }
    if (hp > s_ft_hp) s_ft_hp = hp;                     /* shields coming back */
    if (s_ft_last && now - s_ft_last < 300) s_ft_ms += now - s_ft_last;
    s_ft_last = now;
    if (s_ft_ms > 3000) {
        s_ft_ms = 0;
        if ((v = vside_get(tag, VSIDE_FIRE, 1)) != NULL && v->fail[role] < 60000) {
            v->fail[role]++; s_mem_dirty = 1;
            bot_log("[BOT] memory: vehicle %08X seat %d: 3 s of firing did nothing (%d hit, %d nothing)%s\n", tag, role,
                    v->ok[role], v->fail[role], seat_nogun(tag, role) ? ": no gun here, not firing from it" : "");
        }
    }
}

/* ---- shot speed per weapon (on foot: the weapon's tag; in a vehicle: the vehicle's), learned by watching its own
 * shots: just after it fires, a new fast object near its eye going the way it aims is the shot; its speed (+0x88,
 * units per tick) is kept. Aiming then leads a moving target by distance / speed ticks. A weapon with no shot seen
 * (an instant hit) gets no lead. Saved as "wspd30" lines and shared. 2026-12-05: aim trailed moving targets. ---- */
#define WSPD_MAX 32
/* the miss, learned with the speed (2026-12-05: Captain shot over enemies close by and hit far ones): each of its
 * shots seen while it has a target is followed to where it passes the target; how far above / right of the aim
 * point it went is kept per distance band (near under 10, mid 10-22, far over 22). Aiming moves the aim point the
 * other way by what was learned, so the shots (gun offset, aim assist, everything) end up on the target. */
#define MISS_BANDS 3
typedef struct { uint32_t key; float speed; int n; float cu[MISS_BANDS], cr[MISS_BANDS]; int cn[MISS_BANDS]; } WSpeed;
static V3 s_aim_pt;                 /* where it meant the shots to go (lead included), this tick */
static int s_aim_pt_ok;
static WSpeed s_wspd[WSPD_MAX];
static int s_wspd_n, s_proj_type = -1, s_proj_seen_n;
static DWORD s_proj_until;
static uint32_t s_proj_key, s_aim_key, s_proj_seen[16];
static int miss_band(float d) { return d < 10.0f ? 0 : d < 22.0f ? 1 : 2; }
/* the learned correction at distance d (up, right), between the bands' centres (5, 16, 35) */
static void miss_corr(const WSpeed *w, float d, float *cu, float *cr)
{
    static const float mid[MISS_BANDS] = { 5.0f, 16.0f, 35.0f };
    float u[MISS_BANDS], r[MISS_BANDS];
    int i;
    for (i = 0; i < MISS_BANDS; i++) { u[i] = w->cn[i] >= 4 ? w->cu[i] : 0; r[i] = w->cn[i] >= 4 ? w->cr[i] : 0; }
    if (d <= mid[0]) { *cu = u[0]; *cr = r[0]; return; }
    for (i = 0; i < MISS_BANDS - 1; i++)
        if (d <= mid[i + 1]) {
            float t = (d - mid[i]) / (mid[i + 1] - mid[i]);
            *cu = u[i] + (u[i + 1] - u[i]) * t; *cr = r[i] + (r[i + 1] - r[i]) * t; return;
        }
    *cu = u[MISS_BANDS - 1]; *cr = r[MISS_BANDS - 1];
}
static WSpeed *wspd_get(uint32_t key, int add)
{
    int i;
    for (i = 0; i < s_wspd_n; i++) if (s_wspd[i].key == key) return &s_wspd[i];
    if (!add || !key || s_wspd_n >= WSPD_MAX) return NULL;
    memset(&s_wspd[s_wspd_n], 0, sizeof s_wspd[0]);
    s_wspd[s_wspd_n].key = key;
    return &s_wspd[s_wspd_n++];
}
/* an object's velocity in units per TICK. The game keeps it per second (measured 2026-12-23: players 1.5-1.9, a bullet
 * 400 and 13.3 a tick); read as per tick, every bot aimed 30 times too far ahead of a moving target, and real bullets
 * were left out as too fast, so the learned shot speeds were wrong too (saved again under new names: wspd30, wmi30) */
static V3 vel_at(uint32_t obj)
{
    V3 v = v3_at(obj + 0x88);
    v.x /= 30.0f; v.y /= 30.0f; v.z /= 30.0f;
    return v;
}
static int s_ng_tank;
static int s_corr_off;      /* the gun in hand is aimed without its learned correction */
static void proj_watch(V3 eye, V3 dir, DWORD now)
{
    uint32_t size, hw, data, i;
    float dl = sqrtf(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (now >= s_proj_until || !s_proj_key || dl < 0.5f || !pool(0x4ECBD0, &size, &hw, &data)) return;
    dir.x /= dl; dir.y /= dl; dir.z /= dl;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj, k;
        int t;
        V3 at, v;
        float sp, dx, dy, dz, d;
        WSpeed *w;
        if (!MEM16(e) || !(obj = MEM32(e + 8))) continue;
        t = MEM8(e + 3);
        if (t == 0 || t == s_vehicle_type || t == s_weapon_type || t == 7 || (s_proj_type >= 0 && t != s_proj_type)) continue;
        v = vel_at(obj);
        sp = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
        if (sp < 0.2f || sp > 60.0f) continue;
        at = v3_at(obj + 0x64);
        dx = at.x - eye.x; dy = at.y - eye.y; dz = at.z - eye.z;
        d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > sp + 3.0f || dx * dir.x + dy * dir.y + dz * dir.z < 0) continue;   /* within a tick's flight */
        if ((v.x * dir.x + v.y * dir.y + v.z * dir.z) / sp < 0.9f) continue;   /* going the way it aims */
        {   /* its own shot: the shot's line passes right by its eye (2026-12-05: rifle bullets fly 20 a tick, so
             * they are never seen near it; the line still goes back through the gun) */
            float sx = v.x / sp, sy = v.y / sp, sz = v.z / sp, st = dx * sx + dy * sy + dz * sz;
            float qx = dx - sx * st, qy = dy - sy * st, qz = dz - sz * st;
            if (st < 0 || qx * qx + qy * qy + qz * qz > 2.5f * 2.5f) continue;
        }
        {   /* each shot once: a ring of (salt, index) of the shots counted (2026-12-05: a list of 16 filled up under
             * steady fire and the same shots were counted again every frame) */
            static uint32_t ring[64];
            static int ring_i;
            uint32_t id = ((uint32_t)MEM16(e) << 16) | (i & 0xFFFF);
            for (k = 0; k < 64 && ring[k] != id; k++) {}
            if (k < 64) continue;
            ring[ring_i] = id; ring_i = (ring_i + 1) & 63;
        }
        if (!(w = wspd_get(s_proj_key, 1))) return;
        { int m = w->n < 20 ? w->n : 20; w->speed = m ? (w->speed * m + sp) / (m + 1) : sp; }
        w->n++;
        if (s_aim_pt_ok) {
            /* where the shot passes the point it was meant for: closest approach, across the line from the eye */
            float sx = v.x / sp, sy = v.y / sp, sz = v.z / sp;
            float tx = s_aim_pt.x - eye.x, ty = s_aim_pt.y - eye.y, tz = s_aim_pt.z - eye.z;
            float td = sqrtf(tx * tx + ty * ty + tz * tz), rl = sqrtf(tx * tx + ty * ty);
            float k = (s_aim_pt.x - at.x) * sx + (s_aim_pt.y - at.y) * sy + (s_aim_pt.z - at.z) * sz;
            if (td > 1.5f && td < 60.0f && rl > 0.2f && k > 0) {
                float mx = at.x + sx * k - s_aim_pt.x, my = at.y + sy * k - s_aim_pt.y, mz = at.z + sz * k - s_aim_pt.z;
                float nx = tx / td, ny = ty / td, nz = tz / td, rx = ty / rl, ry = -tx / rl;
                float ux = -ry * nz, uy = rx * nz, uz = ry * nx - rx * ny;
                float mu = mx * ux + my * uy + mz * uz, mr = mx * rx + my * ry;
                int b = miss_band(td);
                if (fabsf(mu) < 3.0f && fabsf(mr) < 3.0f) {
                    if (s_corr_off) { s_mem_dirty = 1; continue; }
                    /* the correction is already in the aim: move it by part of what is still missed */
                    w->cu[b] -= 0.05f * mu; w->cr[b] -= 0.05f * mr;
                    if (w->cu[b] > 1.0f) w->cu[b] = 1.0f; else if (w->cu[b] < -1.0f) w->cu[b] = -1.0f;
                    if (w->cr[b] > 1.0f) w->cr[b] = 1.0f; else if (w->cr[b] < -1.0f) w->cr[b] = -1.0f;
                    if (w->cn[b] < 60000) w->cn[b]++;
                    if (w->cn[b] == 4 || w->cn[b] % 50 == 0)
                        bot_log("[BOT] aim: weapon %08X at %.0f away: shots went %+.2f up %+.2f right of the aim point; aiming %+.2f up %+.2f right now (%d seen)\n",
                                w->key, td, mu, mr, w->cu[b], w->cr[b], w->cn[b]);
                }
            }
        }
        s_mem_dirty = 1;
        if (s_proj_type < 0) { s_proj_type = t; bot_log("[BOT] aim: its shots are objects of type %d\n", t); }
        if (w->n == 1 || w->n == 5 || w->n % 50 == 0)
            bot_log("[BOT] aim: weapon %08X: its shot flies %.2f a tick (%d seen): leading by distance / speed\n", w->key, w->speed, w->n);
    }
}

static uint32_t vtold_mask(uint32_t tag);
static V3 vside_point(uint32_t vobj, int side)
{
    V3 vp = v3_at(vobj + 0x64), vf = v3_at(vobj + 0x70), d;
    float f = side == 2 ? 2.0f : side == 3 ? -2.0f : 0.3f, l = side == 0 ? 1.7f : side == 1 ? -1.7f : 0.0f;
    /* told "middle" (vtold bit 4): the gap in the middle of the side, not the flat tread tops either side of it,
     * where holding X only sits the bot on the tread (the user, 2026-12-05, the Scorpion) */
    if ((vtold_mask(MEM32(vobj)) & 0x10u) && side < 2) f = 0.0f;
    if (s_mp) {
        /* multiplayer: the points above fit a tank; a Ghost or Banshee is half that size and a Warthog or Spectre a
         * bit smaller (2026-12-08 WSL test: 10 of 80 boardings worked from 1.7, steals from 1.3 worked 4 of 7) */
        const char *n = tag_name(MEM32(vobj));
        float k = !n ? 1.0f : strstr(n, "_turret_") ? 0.5f : (strstr(n, "ghost") || strstr(n, "banshee")) ? 0.6f : (strstr(n, "warthog") || strstr(n, "spectre")) ? 0.75f : 1.0f;
        f *= k; l *= k;
    }
    d.x = vp.x + vf.x * f - vf.y * l; d.y = vp.y + vf.y * f + vf.x * l; d.z = vp.z;
    return d;
}

/* a fixed turret: a kind that did not move under throttle, or one standing where the map memory has a turret */
/* vehicle kinds the bot has driven (moved 5 under its own throttle): never a turret, whatever was guessed before
 * (2026-12-05: both Metropolis start tanks were remembered as turrets after a try from a gunner seat). Saved as
 * "vdrove" lines and shared. */
static uint32_t s_drove[64];
static int s_drove_n;
static int drove_has(uint32_t tag) { int i; for (i = 0; i < s_drove_n; i++) if (s_drove[i] == tag) return 1; return 0; }
static void drove_add(uint32_t tag) { if (tag && !drove_has(tag) && s_drove_n < 64) s_drove[s_drove_n++] = tag; }
/* seats learned by trying the throttle (memory "vseat <tag> <seat index> <1 driver | 2 not>"): 2026-12-05 the user
 * sat on a Warthog's gun with the bot in the driver's seat and the bot sat still, because the seat-by-position guess
 * (seat_role) said neither of them was where it expected. With the other player aboard and the vehicle still, the
 * bot presses the throttle for 2.5 s: moved = its seat drives. */
typedef struct { uint32_t tag; int16_t seat; uint8_t role; } VSeat;
static VSeat s_vseat[32];
static int s_vseat_n;
static int vseat_get(uint32_t tag, int seat) { int i; for (i = 0; i < s_vseat_n; i++) if (s_vseat[i].tag == tag && s_vseat[i].seat == seat) return s_vseat[i].role; return 0; }
static void vseat_set(uint32_t tag, int seat, int role)
{
    int i;
    if (!tag || seat < 0) return;
    for (i = 0; i < s_vseat_n; i++) if (s_vseat[i].tag == tag && s_vseat[i].seat == seat) { s_vseat[i].role = (uint8_t)role; return; }
    if (s_vseat_n < 32) { s_vseat[s_vseat_n].tag = tag; s_vseat[s_vseat_n].seat = (int16_t)seat; s_vseat[s_vseat_n].role = (uint8_t)role; s_vseat_n++; }
}
/* multiplayer: where one gets onto a fixed gun, by the game's own test (2026-12-28, the user: "fix the bots getting on the gun
 * turrets"). The seat's entry marker sits on the part that swings round, so it goes with the barrel: from the EYES within 1.0 of
 * it, coming from behind the barrel (90 degrees either way) and looking at it. Node, offset and facing are
 * the seat's in the maps. 0: not one of them */
static int gun_seat(uint32_t vobj, V3 *at, V3 *back, float *c_way, float *c_look)
{
    static const struct { const char *name; int node; V3 at, back; float way, look; } G[4] = {
        { "h_turret_ap", 1, { 0.02f, 0.0f, 0.21f }, { -1.0f, 0.0f, 0.0f }, 0.0f, 0.5f },
        { "c_turret_ap", 3, { 0.11f, 0.0f, 0.0f }, { -0.97f, 0.0f, -0.26f }, 0.0f, 0.5f },
        { "plasma_cannon", 1, { 0.10f, 0.0f, 0.25f }, { -0.87f, 0.0f, 0.5f }, 0.5f, 0.26f },
        { "h_turret_mp", 1, { 0.10f, 0.0f, 0.23f }, { -0.87f, 0.0f, 0.5f }, 0.5f, 0.26f } };      /* the campaign's */
    const char *nm, *e;
    uint32_t block, off, m;
    float s;
    V3 f, l, u, o;
    int i;
    if ((!s_mp && !s_solo) || !vobj || !(nm = tag_name(MEM32(vobj)))) return 0;
    e = strrchr(nm, '\\'); e = e ? e + 1 : nm;
    for (i = 0; i < (s_solo ? 4 : 2) && strcmp(e, G[i].name); i++) {}
    if (i == (s_solo ? 4 : 2)) return 0;
    block = MEM32(vobj + 0x114); off = block >> 16;      /* the node matrices: size, offset; 52 bytes each, the position last */
    if ((block & 0xFFFFu) < (uint32_t)(G[i].node + 1) * 52u || off < 0x100u || off > 0x4000u) return 0;
    m = vobj + off + (uint32_t)G[i].node * 52u; s = MEMF(m); f = v3_at(m + 4); l = v3_at(m + 16); u = v3_at(m + 28); o = v3_at(m + 40);
    at->x = o.x + s * (f.x * G[i].at.x + l.x * G[i].at.y + u.x * G[i].at.z);
    at->y = o.y + s * (f.y * G[i].at.x + l.y * G[i].at.y + u.y * G[i].at.z);
    at->z = o.z + s * (f.z * G[i].at.x + l.z * G[i].at.y + u.z * G[i].at.z);
    back->x = f.x * G[i].back.x + u.x * G[i].back.z; back->y = f.y * G[i].back.x + u.y * G[i].back.z; back->z = f.z * G[i].back.x + u.z * G[i].back.z;
    *c_way = G[i].way; *c_look = G[i].look;
    return dist3d(*at, v3_at(vobj + 0x64)) < 3.0f;
}
static int is_turret(uint32_t vobj)
{
    int i;
    V3 p;
    const char *nm;
    if (!vobj) return 0;
    /* multiplayer maps' fixed guns: objects\vehicles\h_turret_ap (the human machine gun), c_turret_ap (the Covenant one) */
    if ((nm = tag_name(MEM32(vobj))) && strstr(nm, "_turret_")) return 1;
    if (s_mp && nm) {
        if (strstr(nm, "plasma_cannon")) return 1;      /* no car; nobody gets onto it either (find_turret) */      /* a car is no fixed gun, whatever was once remembered where it is parked (District 2026-12-28: Warthogs on old turret marks) */
        static const char *const car[] = { "warthog", "ghost", "banshee", "scorpion", "wraith", "spectre" };
        const char *e = strrchr(nm, '\\'); e = e ? e + 1 : nm;
        for (i = 0; i < 6; i++) if (!strcmp(e, car[i])) return 0;
    }
    if (drove_has(MEM32(vobj))) return 0;
    for (i = 0; i < s_turret_tag_n; i++) if (s_turret_tag[i] == MEM32(vobj)) return 1;
    p = v3_at(vobj + 0x64);
    for (i = 0; i < s_spot_n; i++)
        if (s_spots[i].kind == SPOT_TURRET && dist2d(v3(s_spots[i].x, s_spots[i].y, 0), p) < 1.5f && fabsf(s_spots[i].z - p.z) < 1.5f) return 1;
    return 0;
}
/* how a turret spot went before: uses that kept it fighting, less the ones that got it shot off */
static int turret_score(V3 p)
{
    int i, sc = 0;
    for (i = 0; i < s_spot_n; i++)
        if ((s_spots[i].kind == SPOT_TGOOD || s_spots[i].kind == SPOT_TBAD) && dist3d(v3(s_spots[i].x, s_spots[i].y, s_spots[i].z), p) < 2.5f)
            sc += s_spots[i].kind == SPOT_TGOOD ? s_spots[i].count : -s_spots[i].count;
    return sc;
}


/* ---- the route map: every place the other player (or the bot) walked is a node, each step between two of them an
 * edge, so it knows ground that can be walked and how it joins up. Saved with the map memory and grown every run.
 * A path search over it takes the bot round walls a straight line would run into. An edge it got stuck on while
 * following it counts a failure; three and the edge is no longer used. ---- */
#define NAV_MAX 4096
#define NAV_NB 8
typedef struct { float x, y, z; int16_t nb[NAV_NB]; uint8_t fail[NAV_NB]; uint8_t n; } NavNode;
static NavNode s_nav[NAV_MAX];
static int s_nav_n, s_nav_prev_lead = -1, s_nav_prev_me = -1;
#if 1   /* every bot: does nothing on a map without a .nav file */
/* jumps and drops players made on this map (esp32-360pad/mkmap.py, out of recordings; bot_memory/<map>.nav): run up from
 * p, take off at a, land at b. One way. Lockout is built round them: with every edge a danger it stood on its platform */
typedef struct { V3 p, a, b; int16_t na, nb; uint8_t kind, fail, done; } JumpL;
#define JUMPL_MAX 256
static JumpL s_jl[JUMPL_MAX];
static int s_jl_n, s_jp = -1, s_jp_phase, s_jp_tries, s_nav_fixed;     /* s_jp: the one it is making; fixed: the map came from that file */
static DWORD s_jp_t, s_no_edge_until;
#ifdef H2_BOT_REMOTE
#define BOT_RM 1
#else
#define BOT_RM 0
#endif
#define NAVMAP (BOT_RM || s_nav_fixed)
#endif
#if 1   /* every bot: does nothing on a map without a .nav file */
/* route points learned in the air (someone jumping down): no floor within 0.45 under them. Good for going down only:
 * on Lockout four of them led from the bottom back up to the middle floor, and the bot jumped at the wall for minutes.
 * Game thread, 6 points a call */
static struct { float x, y, z; int8_t air; } s_nav_air[NAV_MAX];     /* air: 0 not checked, 1 floor, 2 air */
static void nav_air_check(uint32_t ignore_obj)
{
    static int at, found;
    int k, n = s_nav_fixed ? 0 : s_nav_n;
    for (k = 0; k < 6 && n > 0; k++) {
        NavNode q;
        V3 a, b;
        if (at >= n) at = 0;
        q = s_nav[at];
        if (!s_nav_air[at].air || s_nav_air[at].x != q.x || s_nav_air[at].y != q.y || s_nav_air[at].z != q.z) {
            a = v3(q.x, q.y, q.z + 0.3f); b = v3(q.x, q.y, q.z - 0.45f);
            s_nav_air[at].x = q.x; s_nav_air[at].y = q.y; s_nav_air[at].z = q.z;
            s_nav_air[at].air = ray_test(ignore_obj, NONE_IDX, a, b, 0x0084000Du) ? 2 : 1;
            if (s_nav_air[at].air == 2) { found++; bot_log("[BOT] route: point %d at %.1f %.1f %.1f is in the air: down only (%d so far)\n", at, q.x, q.y, q.z, found); }
        }
        at++;
    }
}
#endif

/* ---- the level's way forward: the points the other player reached in order, from the start of the level to the
 * farthest anyone has got. The route map above says how places join up; this says which way the level goes on.
 * Grown every run at its far end; the bot walks it when the other player goes idle and tunes it as it goes:
 * a later point it can reach straight away makes the ones in between a detour (skip), a point it cannot get to in
 * 25 s counts a failure (fail), and a point it walked through counts ok. A point skipped or failed three times more
 * than it was walked through is dropped when the memory is saved, so the way straightens out over the runs.
 * veh: 1 = the other player drove that part (the bot stops leading there), 2 = a jump in place (a cutscene or a
 * teleport moved them; there is no walking there). ---- */
#define PROG_MAX 1024
typedef struct { float x, y, z; uint16_t ok, skip, fail; uint8_t veh; } Prog;
static Prog s_prog[PROG_MAX];
static int s_prog_n, s_prog_at = -1;
static DWORD s_prog_far_t;
static int s_run_prog, s_run_led, s_run_cuts, s_run_lead_fails;
static int s_leading, s_lead_i, s_lead_fails, s_lead_done;
static DWORD s_lead_i_t, s_idle_t, s_lead_said;
static V3 s_idle_pos, s_idle_aim;

/* ---- fight learning, one behaviour at a time (2026-12-05, the user: "turn on melee distance") ----
 * Melee distance: each melee press is followed for 0.6 s (no firing meanwhile, so a shot is not taken for the hit);
 * the target losing 0.3 of its shields + body, or dying, is a hit. Tries and hits are kept per enemy kind and weapon
 * held, by the distance at the press, in 0.2 bands from 0.4 to 3.0. The distance used is the far edge of the farthest
 * band (5 tries or more) landing at least half its presses, up to the first band past it that lands less; with no
 * such band, melee from the settings. A band just past it with under 8 tries is tried now and then (once in three
 * approaches). Kept for every map in data\bot_memory\_fight.txt. */
#define MB_N 13
#define MB_LO 0.4f
#define MB_W 0.2f
#define MKEY_MAX 2048      /* 256 was full (2026-12-26): no record for a new enemy + weapon pair, and no lunge with the sword */
typedef struct { uint32_t enemy, weapon; uint16_t tries[MB_N], hits[MB_N]; float said; } MKey;
static MKey s_mk[MKEY_MAX];
static int s_mk_n, s_mk_loaded, s_mk_dirty;
static MKey *s_mp_k;                /* the press being followed */
static int s_mp_band;
static uint32_t s_mp_obj;
static float s_mp_hp, s_mp_d;
static DWORD s_mp_t, s_mtry_t;
static uint32_t s_mtry_unit;
static int s_mtry;
/* the starter memory (2026-12-07, the user: ship what the bots learned on our PCs): bot_starter\<name> next to the
 * exe (installer and ZIP), copied to data\bot_memory the first time this PC has no file of that name. A map this PC
 * already learned keeps its file; a release with a newer starter is merged into it once (mem_starter, 2026-12-24, the
 * user: "the latest and best bot learn to be included with releases"). */
static int starter_file(char *src, size_t n, const char *name)
{
    char exe[MAX_PATH], *slash;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(src, n, "%sbot_starter\\%s", exe, name);
    if (GetFileAttributesA(src) != INVALID_FILE_ATTRIBUTES) return 1;
#ifdef __linux__
    {   /* an AppImage, a container, a service: the program is not in the install folder (H2_DIR), its files are beside it */
        ssize_t l = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (l > 0) {
            exe[l] = 0;
            if ((slash = strrchr(exe, '/')) != NULL) slash[1] = 0;
            snprintf(src, n, "%sbot_starter/%s", exe, name);
            if (GetFileAttributesA(src) != INVALID_FILE_ATTRIBUTES) return 1;
        }
    }
#endif
    return 0;
}
/* a starter this PC has not had yet? its mark (a hash of the file) goes to data\\bot_memory\\_starter.txt */
static int starter_new(const char *src, const char *name)
{
    char path[MAX_PATH], line[128], nm[64], mark[128];
    unsigned h = 2166136261u, was;
    int c, have = 0;
    FILE *f = fopen(src, "rb");
    if (!f) return 0;
    while ((c = getc(f)) != EOF) h = (h ^ (unsigned)c) * 16777619u;
    fclose(f);
    bot_path(path, sizeof path, "bot_memory\\_starter.txt");
    if ((f = fopen(path, "r")) != NULL) {     /* the last line for a name counts */
        while (fgets(line, sizeof line, f)) if (sscanf(line, "%63s %x", nm, &was) == 2 && !strcmp(nm, name)) have = was == h;
        fclose(f);
    }
    if (have) return 0;
    snprintf(mark, sizeof mark, "%s %08X\n", name, h);
    if ((f = fopen(path, "a")) == NULL) return 0;
    fputs(mark, f);
    fclose(f);
    return 1;
}
static void mem_seed(const char *path, const char *name)
{
    char src[MAX_PATH];
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES || !starter_file(src, sizeof src, name)) return;
    if (CopyFileA(src, path, TRUE)) {
        starter_new(src, name);
        SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);   /* a read-only starter would stop the saves */
        bot_log("[BOT] memory: started from the shipped starter memory (%s)\n", name);
    }
}
static void hub_push(const char *name, const char *path);   /* the bot hub (below) */
static void fight_merge(const char *path);
static void hub_pull(const char *name);
static void fight_file(char *out, size_t n)
{
    char dir[MAX_PATH];
    bot_path(dir, sizeof dir, "bot_memory");
    CreateDirectoryA(dir, NULL);
    snprintf(out, n, "%s\\_fight.txt", dir);
}
static void fight_load(void)
{
    char path[MAX_PATH], line[400];
    FILE *f;
    s_mk_loaded = 1;
#if BOT_PAD == 0
    hub_pull("_fight");   /* what the other machines learned (merged once it comes in) */
#endif
    fight_file(path, sizeof path);
    mem_seed(path, "_fight.txt");
    if (!(f = fopen(path, "r"))) return;
    while (fgets(line, sizeof line, f)) {
        unsigned e, w, v[MB_N * 2];
        int b, n = sscanf(line, "melee %X %X %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u",
                          &e, &w, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12],
                          &v[13], &v[14], &v[15], &v[16], &v[17], &v[18], &v[19], &v[20], &v[21], &v[22], &v[23], &v[24], &v[25]);
        if (n != 2 + MB_N * 2 || s_mk_n >= MKEY_MAX) continue;
        memset(&s_mk[s_mk_n], 0, sizeof s_mk[0]);
        s_mk[s_mk_n].enemy = e; s_mk[s_mk_n].weapon = w;
        for (b = 0; b < MB_N; b++) { s_mk[s_mk_n].tries[b] = (uint16_t)v[b * 2]; s_mk[s_mk_n].hits[b] = (uint16_t)v[b * 2 + 1]; }
        s_mk_n++;
    }
    fclose(f);
    bot_log("[BOT] fight: melee distances loaded for %d enemy + weapon pairs\n", s_mk_n);
    /* every time: the record with more tries stays, and only player 1's bot saves the file */
    if (LEARN_ON && starter_file(path, sizeof path, "_fight.txt")) fight_merge(path);
}
static void fight_save(void)
{
    char path[MAX_PATH];
    FILE *f;
    int i, b;
    if (!s_mk_dirty || !LEARN_ON) return;
    fight_file(path, sizeof path);
#if BOT_PAD > 0
    return;   /* split screen: player 1's bot keeps the fight file; this one learns for this session only */
#endif
    if (!(f = fopen(path, "w"))) return;
    fprintf(f, "# Halo 2 co-op bot fight memory, every map (written by the bot; delete the file to forget)\n"
               "# melee <enemy tag> <weapon tag> then tries hits for each 0.2 band from 0.4 to 3.0\n");
    for (i = 0; i < s_mk_n; i++) {
        fprintf(f, "melee %08X %08X", s_mk[i].enemy, s_mk[i].weapon);
        for (b = 0; b < MB_N; b++) fprintf(f, " %u %u", s_mk[i].tries[b], s_mk[i].hits[b]);
        fputc('\n', f);
    }
    fclose(f);
    s_mk_dirty = 0;
    hub_push("_fight", path);   /* to the bot hub (player 1's bot only: see above) */
}
static MKey *mk_get(uint32_t enemy, uint32_t weapon)
{
    int i;
    if (!s_mk_loaded) fight_load();
    for (i = 0; i < s_mk_n; i++) if (s_mk[i].enemy == enemy && s_mk[i].weapon == weapon) return &s_mk[i];
    if (s_mk_n >= MKEY_MAX) return NULL;
    memset(&s_mk[s_mk_n], 0, sizeof s_mk[0]);
    s_mk[s_mk_n].enemy = enemy; s_mk[s_mk_n].weapon = weapon;
    return &s_mk[s_mk_n++];
}
static float s_hb_beh; static DWORD s_hb_t;
static int s_hr_now;        /* how deep the weapon in hand goes into a Hunter (hunter_rank) */
static int s_dash;
/* a Hunter (campaign, alone): its front and its shield stop everything, its back is bare. In close, round it with its swing,
 * and at its back; from farther off side to side past its beam. 1: *mv set */
static int hunter_dance(V3 me, uint32_t mine, const Enemy *t, const Enemy *en, int n_en, DWORD now, V3 *mv)
{
    static uint32_t who; static float dir = 1.0f, body; static DWORD dir_t, say_t; static V3 at0; static DWORD at_t;
    V3 h = v3_at(t->obj + 0x64), f = v3_at(t->obj + 0x70);
    float rx = me.x - h.x, ry = me.y - h.y, d = sqrtf(rx * rx + ry * ry), fl = sqrtf(f.x * f.x + f.y * f.y), side, r;
    int i;
    if (d < 0.05f || fl < 0.05f) return 0;
    rx /= d; ry /= d;
    s_hb_beh = (rx * f.x + ry * f.y) / fl; s_hb_t = now;
    side = (f.x * ry - f.y * rx) / fl;       /* > 0: on its left */
    if (who != t->unit) { who = t->unit; body = 1.0f; dir = side >= 0 ? 1.0f : -1.0f; dir_t = now; }
    if (now - say_t > 1000 && d < 12.0f) { say_t = now; bot_log("[BOT] hunter: %.1f away, %s it (%.2f), its body %.2f%s\n", d, s_hb_beh < -0.35f ? "behind" : s_hb_beh > 0.5f ? "before" : "beside", s_hb_beh, MEMF(t->obj + 0xEC), MEMF(t->obj + 0xEC) < body - 0.01f ? " (hurt)" : ""); body = MEMF(t->obj + 0xEC); }
    if (now - at_t > 700) { if (at_t && dist2d(me, at0) < 0.25f && now - dir_t > 900) { dir = -dir; dir_t = now; } at0 = me; at_t = now; }      /* a wall in the way: the other way round */
    if (s_dash && d > 1.7f) return 0;      /* running for the next place: not round and round it */
    if (d > 3.5f) {
        int deep = s_hr_now >= 5;
        if (now - dir_t > 1100) { dir = -dir; dir_t = now; }
        if (MEMF(mine + 0xF0) < 0.5f) return 0;       /* the shields first */
        side = deep ? d < 6.0f ? 0.8f : d > 10.0f ? -0.8f : 0.0f : -1.0f;       /* a sniper's rifle in hand: from out of its reach */
        mv->x = rx * side + -ry * dir * 0.9f; mv->y = ry * side + rx * dir * 0.9f; mv->z = 0;
        return 1;
    }
    if (s_hb_beh < -0.2f && now - dir_t > 400) { float n = side >= 0 ? 1.0f : -1.0f; if (n != dir) { dir = n; dir_t = now; } }      /* nearly behind: on the shorter way to the middle of its back */
    r = s_hb_beh < -0.2f ? 1.0f : 1.7f;
    mv->x = -ry * dir + rx * (r - d) * 1.2f; mv->y = rx * dir + ry * (r - d) * 1.2f; mv->z = 0;
    if (s_hb_beh < -0.9f) { mv->x = rx * (r - d); mv->y = ry * (r - d); }
    for (i = 0; i < n_en; i++)       /* the other one near: not into its arms */
        if (en[i].unit != t->unit && en[i].d < 3.0f && enemy_kind(en[i].obj) == EK_HUNTER) { mv->x += (me.x - en[i].at.x) / en[i].d * 0.7f; mv->y += (me.y - en[i].at.y) / en[i].d * 0.7f; }
    return 1;
}
static float mk_range(const MKey *k)
{
    float r = -1;
    int b;
    for (b = 0; b < MB_N; b++) {
        if (k->tries[b] < 5) continue;
        if (k->hits[b] * 2 >= k->tries[b]) r = MB_LO + (b + 1) * MB_W;
        else if (r > 0) break;
    }
    if (r > 0) return r;
    r = SET(S_MELEE);
    /* never learned a good one: at least below the distances that keep missing (22 swings at 1.0-1.2, 2 hits). Not in multiplayer: 40% fewer swings, more deaths (174 against 159 in 10 matches, 2026-12-26) */
    if (s_newf && !s_mp) for (b = MB_N - 1; b >= 2; b--) if (MB_LO + b * MB_W < r - 0.05f) { if (k->tries[b] >= 5 && k->hits[b] * 2 < k->tries[b]) r = MB_LO + b * MB_W; else break; }
    return r;
}
static int mb_band(float d) { int b = (int)((d - MB_LO) / MB_W); return b < 0 ? 0 : b >= MB_N ? MB_N - 1 : b; }
static int s_only_sword;
static DWORD s_lunge_t;      /* campaign, sword in hand: this press is the trigger (the lunge). B with the sword hit 11 of 104 Elites (The Arbiter, 2026-12-25) */
#define LUNGE_D 2.4f
static int blade_flat(uint32_t w) { return w && MEMF(w + 0x184) >= 0.985f && strstr(tag_name(MEM32(w)), "energy_blade") != NULL; }      /* its battery is used up: no better than a fist */
static int sword_in(uint32_t w) { return w && strstr(tag_name(MEM32(w)), "energy_blade") != NULL && !blade_flat(w); }
static int flood_bomb(uint32_t obj) { const char *n = obj ? tag_name(MEM32(obj)) : NULL; return n && strstr(n, "carrier") != NULL; }      /* a Flood carrier: bursts when it is hit or near, enough to kill from full shields */
static int sword_has(uint32_t unit)      /* in the hand or on the back */
{
    int k;
    for (k = 0; k < 4; k++) { uint32_t o = MEM32(unit + 0x218 + k * 4), p; if (o != NONE_IDX && (p = object_ptr(o)) && sword_in(p)) return 1; }
    return 0;
}
static int holds_sword(uint32_t obj) { uint32_t wi, wo = current_weapon(obj, &wi); return wo && strstr(tag_name(MEM32(wo)), "energy_blade") != NULL; }
/* Flood with a gun that kills at once up close (Sacred Icon's ledge, 2026-12-29: full shields to dead in a second, three times) */
static int holds_deadly(uint32_t obj) { uint32_t wi, wo = current_weapon(obj, &wi); const char *n = wo ? tag_name(MEM32(wo)) : NULL; return n && (strstr(n, "shotgun") || strstr(n, "rocket_launcher") || strstr(n, "flak_cannon")); }
/* the melee decision: 1 = press B now */
/* every weapon it carries is empty (one that takes no rounds counts as loaded) */
static DWORD s_empty_look; static int s_all_empty; static DWORD s_dry_run;      /* running on with nothing to shoot */
static int all_empty(uint32_t mine)
{
    int k, any = 0;
    for (k = 0; k < 4; k++) {
        uint32_t o = MEM32(mine + 0x218 + k * 4), p;
        if (o == NONE_IDX || !(p = object_ptr(o))) continue;
        if (s_solo && energy_named(MEM32(p)) && weapon_rounds(p) <= 0) { any = 1; continue; }      /* its battery is used up */
        if (weapon_rounds(p) > 0 || (!mag_of(MEM32(p)) && !blade_flat(p)) || energy_named(MEM32(p))) return 0;
        any = 1;
    }
    return any;
}
static int fight_melee(uint32_t mine, const Enemy *t, int *nofire, DWORD now)
{
    uint32_t widx, w, et;
    MKey *k;
    float r, hp;
    *nofire = 0;
    if (SET(S_LMELEE) == 0 || !t->obj) return t->d < SET(S_MELEE);
    if (s_mp_k) {   /* a press being followed */
        if (now - s_mp_t < 600) {
            float h = MEMF(s_mp_obj + 0xF0) + MEMF(s_mp_obj + 0xEC);
            *nofire = 1;
            if (h <= 0.001f || s_mp_hp - h >= 0.3f) s_mp_t = now - 600;   /* a hit: no need to wait */
            else return 0;
        }
        {
            float h = MEMF(s_mp_obj + 0xF0) + MEMF(s_mp_obj + 0xEC);
            int hit = h <= 0.001f || s_mp_hp - h >= (s_solo && enemy_kind(s_mp_obj) == EK_FLOOD ? 0.05f : 0.3f), b = s_mp_band;      /* a blow takes less of the Flood's health */
            if (fight_learns()) {
                if (s_mp_k->tries[b] < 60000) { s_mp_k->tries[b]++; if (hit) s_mp_k->hits[b]++; }
                s_mk_dirty = 1; s_mem_dirty = 1;
            }
            bot_log("[BOT] fight: melee at %.1f on %08X with %08X: %s (%.1f-%.1f: %u of %u hit)\n", s_mp_d, s_mp_k->enemy,
                    s_mp_k->weapon, hit ? "hit" : "missed", MB_LO + b * MB_W, MB_LO + (b + 1) * MB_W, s_mp_k->hits[b], s_mp_k->tries[b]);
            r = mk_range(s_mp_k);
            if (fabsf(r - s_mp_k->said) > 0.01f) {
                bot_log("[BOT] fight: melee distance on %08X with %08X is now %.1f (was %.1f)\n", s_mp_k->enemy, s_mp_k->weapon, r,
                        s_mp_k->said > 0 ? s_mp_k->said : SET(S_MELEE));
                s_mp_k->said = r;
            }
            s_mp_k = NULL;
            if (now - s_mp_t < 900) return 0;   /* the melee is still swinging */
        }
    }
    if (s_solo && flood_bomb(t->obj)) return 0;
    if (s_solo) { float up = t->at.z - MEMF(mine + 0x38); if (up > 1.2f || up < -0.6f) return 0; }      /* one floating over or under him (Cairo's docks: 0 of 5 blows): shots */
    if (s_newf && s_melee_press && now - s_melee_press < 950) return 0;    /* still swinging: a press now does nothing and counted as a miss */
    w = current_weapon(mine, &widx);
    et = MEM32(t->obj);
    if (s_newm && w && (int16_t)MEM16(w + 0x22C) > 0 && strstr(tag_name(MEM32(w)), "shotgun") && !(s_solo && enemy_kind(t->obj) == EK_ELITE && MEMF(t->obj + 0xF0) <= 0.02f && t->d < 1.2f)) return 0;      /* (an Elite whose shields just broke: the punch ends it) a loaded shotgun does it better (Flood, 2026-12-26: 1 of 19 swings hit) */
    if (s_solo && w && (int16_t)MEM16(w + 0x22C) > 0 && strstr(tag_name(MEM32(w)), "smg") && enemy_kind(t->obj) == EK_FLOOD && MEMF(t->obj + 0xF0) + MEMF(t->obj + 0xEC) > 0.2f) return 0;      /* a loaded SMG takes far more in that time than a punch */
    if (s_solo && w && (int16_t)MEM16(w + 0x22C) > 0 && enemy_kind(t->obj) == EK_BRUTE && MEMF(t->obj + 0xF0) + MEMF(t->obj + 0xEC) > 0.25f) return 0;      /* a punching match with a Brute is lost (Gravemind, 2026-12-26: 1 of 14 swings told, with 69 needles left) */
    {
    int lunge = s_newf && sword_in(w);
    if (!(k = mk_get(et, w ? MEM32(w) ^ (lunge ? 1u : 0u) : 0))) { if (lunge && t->d < LUNGE_D) { s_lunge_t = now; return 1; } return t->d < SET(S_MELEE); }
    if (s_solo && enemy_kind(t->obj) == EK_FLOOD) {      /* counted as misses before the fix: start its record again */
        static uint8_t fresh[MKEY_MAX];
        int b, tr = 0, hi = 0;
        if (!fresh[k - s_mk]) {
            fresh[k - s_mk] = 1;
            for (b = 0; b < MB_N; b++) { tr += k->tries[b]; hi += k->hits[b]; }
            if (tr >= 6 && hi * 5 < tr) { memset(k->tries, 0, sizeof k->tries); memset(k->hits, 0, sizeof k->hits); }
        }
    }
    r = lunge ? LUNGE_D : mk_range(k);
    if (lunge && t->d < r) s_lunge_t = now;
    }
    if (t->d >= r) {   /* farther: now and then a try in the band just past it */
        int b = mb_band(t->d);
        if (t->d >= r + 0.4f || t->d >= MB_LO + MB_N * MB_W || k->tries[b] >= 8 || !fight_learns()) return 0;
        if (t->unit != s_mtry_unit || now - s_mtry_t > 4000) { s_mtry_unit = t->unit; s_mtry_t = now; s_mtry = (now / 16) % 3 == 0; }
        if (!s_mtry) return 0;
    }
    hp = MEMF(t->obj + 0xF0) + MEMF(t->obj + 0xEC);
    if (hp <= 0.001f) return 0;
    s_mp_k = k; s_mp_band = mb_band(t->d); s_mp_obj = t->obj; s_mp_hp = hp; s_mp_d = t->d; s_mp_t = now;
    *nofire = 1;
    return 1;
}

static void mem_file(char *out, size_t n, const char *map)
{
    char dir[MAX_PATH];
    bot_path(dir, sizeof dir, "bot_memory");
    CreateDirectoryA(dir, NULL);
#ifdef H2_BOT_REMOTE
    if (map[0] != '_') { snprintf(out, n, "%s\\%s_net.txt", dir, map); return; }
#endif
    snprintf(out, n, "%s\\%s.txt", dir, map);
}

static void mem_send(const char *map, const char *path);
static void mem_merge(const char *path);
static void peer_file(char *out, size_t n, const char *map);
static void cap_reset(void);

/* the bots on this PC (split screen) share data\bot_memory: one writes at a time, and a save first merges what
 * another wrote since this one last read or wrote the file */
static HANDLE s_mem_mutex;
static FILETIME s_mem_seen;          /* the map file's write time when this bot last loaded or wrote it */
static void mem_lock(void)
{
    if (!s_mem_mutex) {
        char name[64];
        snprintf(name, sizeof name, "Local\\H2BotMemory%lu", (unsigned long)GetCurrentProcessId());
        s_mem_mutex = CreateMutexA(NULL, FALSE, name);
    }
    if (s_mem_mutex) WaitForSingleObject(s_mem_mutex, 3000);
}
static void mem_unlock(void) { if (s_mem_mutex) ReleaseMutex(s_mem_mutex); }
static int file_time(const char *path, FILETIME *ft)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) { ft->dwLowDateTime = ft->dwHighDateTime = 0; return 0; }
    *ft = a.ftLastWriteTime;
    return 1;
}

/* a link nav_learn could have made: under 4 across, under 1.5 up or down. 2026-12-07 a test PC, Ivory Tower: 160 links of
 * 4.5-25 (old nodes tied to new ones across walls) turned up during auto138's second deathmatch; routes ran into walls
 * and bot 2 sat stuck. Where they come from is not known yet: load and merge drop them and say so. */
static int s_bad_links;
static int nav_link_ok(int a, int b)
{
    return dist2d(v3(s_nav[a].x, s_nav[a].y, 0), v3(s_nav[b].x, s_nav[b].y, 0)) < 4.05f && fabsf(s_nav[a].z - s_nav[b].z) < 1.55f;
}
static void nav_bad_link(const char *where, int a, int b, int fa, int fb)
{
    if (++s_bad_links <= 12)
        bot_log("[BOT] memory: %s: link %d-%d (file %d-%d) is %.1f long, %.1f up: not a walk, dropped\n", where, a, b, fa, fb,
                dist2d(v3(s_nav[a].x, s_nav[a].y, 0), v3(s_nav[b].x, s_nav[b].y, 0)), s_nav[b].z - s_nav[a].z);
}

static void mem_save(void)
{
    char path[MAX_PATH];
    FILE *f;
    int i;
    FILETIME ft;
    fight_save();
    if (!s_mem_map[0] || !LEARN_ON) return;
    mem_file(path, sizeof path, s_mem_map);
    mem_lock();
    if (file_time(path, &ft) && CompareFileTime(&ft, &s_mem_seen) != 0) {
        bot_log("[BOT] memory: %s changed since this bot read it (another bot on this PC): merging it first\n", s_mem_map);
        mem_merge(path);
    }
    if (!(f = fopen(path, "w"))) { mem_unlock(); return; }
    fprintf(f, "# Halo 2 co-op bot memory for %s (written by the bot; delete the file to forget the map)\n", s_mem_map);
    fprintf(f, "runs %d\nminutes %.1f\ndeaths %d\nfalls %d\nstucks %d\npush %.2f\ncover %.2f\n",
            s_mem_runs, s_mem_minutes, s_mem_deaths, s_mem_falls, s_mem_stucks, s_adapt_push, s_adapt_cover);
    for (i = 0; i < s_hist_n; i++)
        fprintf(f, "hist %d %.1f %d %d %d\n", s_hist[i].run, s_hist[i].minutes, s_hist[i].deaths, s_hist[i].stucks, s_hist[i].falls);
    for (i = 0; i < s_spot_n; i++)
        fprintf(f, "spot %s %.2f %.2f %.2f %d %d\n", s_spot_names[s_spots[i].kind], s_spots[i].x, s_spots[i].y, s_spots[i].z,
                s_spots[i].count, s_spots[i].esc);
    for (i = 0; i < s_vside_n; i++)
        fprintf(f, "vside %08X %d %d %d %d %d %d %d %d %d\n", s_vside[i].tag, s_vside[i].job, s_vside[i].ok[0], s_vside[i].ok[1],
                s_vside[i].ok[2], s_vside[i].ok[3], s_vside[i].fail[0], s_vside[i].fail[1], s_vside[i].fail[2], s_vside[i].fail[3]);
    for (i = 0; i < s_vval_n; i++) if (s_vval[i].secs > 0) fprintf(f, "vvalue %08X %.2f %.1f\n", s_vval[i].tag, s_vval[i].dmg, s_vval[i].secs);
    for (i = 0; i < s_drove_n; i++) fprintf(f, "vdrove %08X\n", s_drove[i]);
    for (i = 0; i < s_vseat_n; i++) fprintf(f, "vseat %08X %d %d\n", s_vseat[i].tag, s_vseat[i].seat, s_vseat[i].role);
    for (i = 0; i < s_vtold_n; i++) fprintf(f, "vtold %08X %X\n", s_vtold[i].tag, s_vtold[i].mask);
    for (i = 0; i < s_wspd_n; i++) if (s_wspd[i].n >= 3) fprintf(f, "wspd30 %08X %.3f %d\n", s_wspd[i].key, s_wspd[i].speed, s_wspd[i].n);
    for (i = 0; i < s_wspd_n; i++) if (s_wspd[i].cn[0] + s_wspd[i].cn[1] + s_wspd[i].cn[2] > 0)
        fprintf(f, "wmi30 %08X %.3f %.3f %d %.3f %.3f %d %.3f %.3f %d\n", s_wspd[i].key, s_wspd[i].cu[0], s_wspd[i].cr[0], s_wspd[i].cn[0],
                s_wspd[i].cu[1], s_wspd[i].cr[1], s_wspd[i].cn[1], s_wspd[i].cu[2], s_wspd[i].cr[2], s_wspd[i].cn[2]);
    chal_write(f);
    for (i = 0; i < s_nav_n; i++) fprintf(f, "node %.2f %.2f %.2f\n", s_nav[i].x, s_nav[i].y, s_nav[i].z);
    {
        /* tuning: a point the bot skipped or failed three times more than it walked through it goes (never the
         * last one: it is how far anyone has got). Indexes after it move down. */
        int k, w = 0, dropped = 0, at = -1, li = -1;
        float prev_z = s_prog_n ? s_prog[0].z : 0;
        for (k = 0; k < s_prog_n; k++) {
            Prog *q = &s_prog[k];
            int drop = k > 0 && k < s_prog_n - 1 && !q->veh && (int)q->skip + q->fail >= (int)q->ok + 3, j;
            /* never a lift ride (or a drop) or the 4 points leading to it: those fail until the bots learn to
             * press the switch, and losing them left the way forward jumping from the walkway straight to the
             * bottom (The Arbiter, Captain's memory, 2026-12-06) */
            if (drop && k > 0 && fabsf(q->z - prev_z) > 2.5f) drop = 0;
            for (j = k; drop && j <= k + 4 && j + 1 < s_prog_n; j++)
                if (fabsf(s_prog[j + 1].z - s_prog[j].z) > 2.5f) drop = 0;
            prev_z = q->z;
            if (k == s_prog_at) at = drop ? w - 1 : w;           /* a dropped point: the one before it */
            if (k == s_lead_i) li = w;                           /* a dropped point: the one after it */
            if (drop) { dropped++; continue; }
            s_prog[w++] = *q;
        }
        if (dropped) bot_log("[BOT] memory: way forward on %s straightened: %d detour points dropped (%d left)\n", s_mem_map, dropped, w);
        if (s_prog_at >= 0) s_prog_at = at;
        s_lead_i = li >= 0 ? li : w;
        s_prog_n = w;
    }
    for (i = 0; i < s_prog_n; i++)
        fprintf(f, "prog %.2f %.2f %.2f %d %d %d %d\n", s_prog[i].x, s_prog[i].y, s_prog[i].z, s_prog[i].veh, s_prog[i].ok,
                s_prog[i].skip, s_prog[i].fail);
    for (i = 0; i < s_nav_n; i++) {
        int k;
        for (k = 0; k < s_nav[i].n; k++)
            if (s_nav[i].nb[k] > i) fprintf(f, "edge %d %d %d\n", i, s_nav[i].nb[k], s_nav[i].fail[k]);
    }
    fclose(f);
    file_time(path, &s_mem_seen);
    mem_unlock();
    s_mem_dirty = 0;
#if BOT_PAD == 0
    mem_send(s_mem_map, path);   /* to the other bot (data\\bot_send.txt) */
    hub_push(s_mem_map, path);   /* and to the bot hub (data\\bot_hub.txt) */
#endif
}

#if 1   /* every bot: does nothing on a map without a .nav file */
static int nav_find(V3 p, float r, float dzmax);
static void nav_file_load(const char *map)
{
    char path[MAX_PATH], line[160], name[96];
    FILE *f;
    int i;
    s_nav_fixed = 0; s_jl_n = 0; s_jp = -1;
    snprintf(name, sizeof name, "%s", map);
    mem_file(path, sizeof path, name);
    i = (int)strlen(path);
    if (i > 8) strcpy(path + i - (BOT_RM ? 8 : 4), ".nav");     /* <map>_net.txt, <map>.txt */
    if (!(f = fopen(path, "r"))) return;
    s_nav_n = 0;
    while (fgets(line, sizeof line, f)) {
        float x, y, z; int a, b, k, n; JumpL j;
        if (sscanf(line, "node %f %f %f", &x, &y, &z) == 3) {
            if (s_nav_n < NAV_MAX) { memset(&s_nav[s_nav_n], 0, sizeof s_nav[0]); s_nav[s_nav_n].x = x; s_nav[s_nav_n].y = y; s_nav[s_nav_n].z = z; s_nav_n++; }
        } else if (sscanf(line, "edge %d %d", &a, &b) == 2) {
            if (a >= 0 && b >= 0 && a < s_nav_n && b < s_nav_n && a != b && s_nav[a].n < NAV_NB && s_nav[b].n < NAV_NB) {
                s_nav[a].nb[s_nav[a].n] = (int16_t)b; s_nav[a].fail[s_nav[a].n++] = 0;
                s_nav[b].nb[s_nav[b].n] = (int16_t)a; s_nav[b].fail[s_nav[b].n++] = 0;
            }
        } else if (sscanf(line, "jump %d %f %f %f %f %f %f %f %f %f %d", &k, &j.p.x, &j.p.y, &j.p.z, &j.a.x, &j.a.y, &j.a.z, &j.b.x, &j.b.y, &j.b.z, &n) == 11 && s_jl_n < JUMPL_MAX) {
            j.kind = (uint8_t)k; j.fail = j.done = 0;
            j.na = (int16_t)nav_find(j.a, 1.2f, 0.6f); j.nb = (int16_t)nav_find(j.b, 1.2f, 0.6f);
            if (j.na >= 0 && j.nb >= 0 && j.na != j.nb) s_jl[s_jl_n++] = j;
        }
    }
    fclose(f);
    s_nav_fixed = 1;
    bot_log("[BOT] route: map from recordings for %s: %d floor points, %d jumps and drops\n", map, s_nav_n, s_jl_n);
}
#endif
static void mem_load(const char *map)
{
    s_bad_links = 0;
    char path[MAX_PATH], line[160], kind[16];
    FILE *f;
    snprintf(s_mem_map, sizeof s_mem_map, "%s", map);
    s_spot_n = 0; s_mem_runs = s_mem_deaths = s_mem_falls = s_mem_stucks = 0;
    s_nav_n = 0; s_nav_prev_lead = s_nav_prev_me = -1; s_hist_n = 0;
    s_prog_n = 0; s_prog_at = -1; s_prog_far_t = 0; s_leading = 0; s_lead_done = 0;
    s_mem_minutes = s_adapt_push = s_adapt_cover = 0;
    s_vside_n = 0;
    chal_map_reset();
    cap_reset();
    mem_file(path, sizeof path, map);
    {
        char name[96];
        snprintf(name, sizeof name, "%s.txt", map);
        mem_seed(path, name);
    }
    file_time(path, &s_mem_seen);
    if ((f = fopen(path, "r")) != NULL) {
        while (fgets(line, sizeof line, f)) {
            Spot sp;
            float nx, ny, nz;
            int ea, eb, ef;
            Hist h;
            sp.esc = -1;
            int pv, po, ps, pf;
            if (chal_line(line, 0)) {}
            else if (sscanf(line, "prog %f %f %f %d %d %d %d", &nx, &ny, &nz, &pv, &po, &ps, &pf) == 7) {
                if (s_prog_n < PROG_MAX) {
                    Prog *q = &s_prog[s_prog_n++];
                    q->x = nx; q->y = ny; q->z = nz; q->veh = (uint8_t)pv;
                    q->ok = (uint16_t)po; q->skip = (uint16_t)ps; q->fail = (uint16_t)pf;
                }
            }
            else if (sscanf(line, "node %f %f %f", &nx, &ny, &nz) == 3) {
                if (s_nav_n < NAV_MAX) { memset(&s_nav[s_nav_n], 0, sizeof s_nav[0]); s_nav[s_nav_n].x = nx; s_nav[s_nav_n].y = ny; s_nav[s_nav_n].z = nz; s_nav_n++; }
            }
            else if (sscanf(line, "edge %d %d %d", &ea, &eb, &ef) == 3) {
                if (ea >= 0 && eb >= 0 && ea < s_nav_n && eb < s_nav_n && ea != eb && !nav_link_ok(ea, eb)) nav_bad_link("load", ea, eb, ea, eb);
                else if (ea >= 0 && eb >= 0 && ea < s_nav_n && eb < s_nav_n && ea != eb && s_nav[ea].n < NAV_NB && s_nav[eb].n < NAV_NB) {
                    s_nav[ea].nb[s_nav[ea].n] = (int16_t)eb; s_nav[ea].fail[s_nav[ea].n++] = (uint8_t)ef;
                    s_nav[eb].nb[s_nav[eb].n] = (int16_t)ea; s_nav[eb].fail[s_nav[eb].n++] = (uint8_t)ef;
                }
            }
            else if (sscanf(line, "hist %d %f %d %d %d", &h.run, &h.minutes, &h.deaths, &h.stucks, &h.falls) == 5) {
                if (s_hist_n < MEM_HIST) s_hist[s_hist_n++] = h;
            }
            else if (sscanf(line, "spot %15s %f %f %f %d %d", kind, &sp.x, &sp.y, &sp.z, &sp.count, &sp.esc) >= 5) {
                int k;
                for (k = 0; k < SPOT_KINDS && strcmp(kind, s_spot_names[k]); k++) {}
                if (k < SPOT_KINDS && s_spot_n < MEM_SPOTS) { sp.kind = k; s_spots[s_spot_n++] = sp; }
            }
            else if (!strncmp(line, "vdrove ", 7)) { unsigned k; if (sscanf(line + 7, "%x", &k) == 1) drove_add(k); }
            else if (!strncmp(line, "vseat ", 6)) { unsigned k; int st, ro; if (sscanf(line + 6, "%x %d %d", &k, &st, &ro) == 3 && (ro == 1 || ro == 2)) vseat_set(k, st, ro); }
            else if (!strncmp(line, "vtold ", 6)) { unsigned k, m; if (sscanf(line + 6, "%x %x", &k, &m) == 2) vtold_set(k, m & 0x1Fu); }
            else if (!strncmp(line, "vvalue ", 7)) {
                unsigned k; float dm, sc; VVal *v;
                if (sscanf(line + 7, "%x %f %f", &k, &dm, &sc) == 3 && (v = vval_get(k, 1)) && v->secs < sc) { v->dmg = dm; v->secs = sc; }
            }
            else if (!strncmp(line, "wspd30 ", 7)) {
                unsigned k; float sp; int n; WSpeed *w;
                if (sscanf(line + 7, "%x %f %d", &k, &sp, &n) == 3 && (w = wspd_get(k, 1)) && w->n < n) { w->speed = sp; w->n = n; }
            }
            else if (!strncmp(line, "wmi30 ", 6)) {
                unsigned k; float a[6]; int c[3]; WSpeed *w;
                if (sscanf(line + 6, "%x %f %f %d %f %f %d %f %f %d", &k, &a[0], &a[1], &c[0], &a[2], &a[3], &c[1], &a[4], &a[5], &c[2]) == 10 &&
                    (w = wspd_get(k, 1)) && w->cn[0] + w->cn[1] + w->cn[2] < c[0] + c[1] + c[2]) {
                    int j; for (j = 0; j < 3; j++) { w->cu[j] = a[j * 2]; w->cr[j] = a[j * 2 + 1]; w->cn[j] = c[j]; }
                }
            }
            else if (!strncmp(line, "vside ", 6)) {
                unsigned vt;
                int vj, o0, o1, o2, o3, f0, f1, f2, f3;
                if (sscanf(line + 6, "%x %d %d %d %d %d %d %d %d %d", &vt, &vj, &o0, &o1, &o2, &o3, &f0, &f1, &f2, &f3) == 10) {
                    VSide *v = vside_get(vt, vj, 1);
                    if (v) { v->ok[0] = (uint16_t)o0; v->ok[1] = (uint16_t)o1; v->ok[2] = (uint16_t)o2; v->ok[3] = (uint16_t)o3;
                             v->fail[0] = (uint16_t)f0; v->fail[1] = (uint16_t)f1; v->fail[2] = (uint16_t)f2; v->fail[3] = (uint16_t)f3; }
                }
            }
            else if (sscanf(line, "runs %d", &s_mem_runs) == 1) {}
            else if (sscanf(line, "minutes %f", &s_mem_minutes) == 1) {}
            else if (sscanf(line, "deaths %d", &s_mem_deaths) == 1) {}
            else if (sscanf(line, "falls %d", &s_mem_falls) == 1) {}
            else if (sscanf(line, "stucks %d", &s_mem_stucks) == 1) {}
            else if (sscanf(line, "push %f", &s_adapt_push) == 1) {}
            else if (sscanf(line, "cover %f", &s_adapt_cover) == 1) {}
        }
        fclose(f);
    }
    peer_file(path, sizeof path, map);   /* what the other bot learned here */
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) mem_merge(path);
    {
        char name[96];
        snprintf(name, sizeof name, "%s.txt", map);
        if (LEARN_ON && starter_file(path, sizeof path, name) && starter_new(path, name)) {
            bot_log("[BOT] memory: a newer starter memory for %s came with this version: adding it to what is known here\n", map);
            mem_merge(path);
            mem_save();
        }
    }
#if BOT_PAD == 0
    hub_pull(map);   /* what every other machine learned here (merged in hub_poll once it comes in) */
#endif
#if 1   /* every bot: does nothing on a map without a .nav file */
    nav_file_load(map);
#endif
}

/* what this run taught it, and how it compares with the runs before (the log) */
static void mem_report(const char *when, DWORD now)
{
    float minutes = (now - s_run_t0) / 60000.0f, avg_stuck = 0, avg_death = 0, mins = 0;
    int i, edges = 0;
    for (i = 0; i < s_nav_n; i++) edges += s_nav[i].n;
    for (i = 0; i < s_hist_n; i++) { avg_stuck += s_hist[i].stucks; avg_death += s_hist[i].deaths; mins += s_hist[i].minutes; }
    bot_log("[BOT] memory report (%s) for %s, run %d, %.0f min: learned %d new route points and %d links (route map now "
            "%d points, %d links), %d escapes, %d cover spots, %d enemy spots; used routes %d times, %d links failed; "
            "%d stuck, %d deaths, %d falls this run%s\n", when, s_mem_map, s_mem_runs, minutes, s_run_nodes, s_run_edges,
            s_nav_n, edges / 2, s_run_escapes, s_run_covers, s_run_enemies, s_run_routes, s_run_edge_fails, s_run_stucks,
            s_run_deaths, s_run_falls, LEARN_ON ? "" : " (learning off: nothing kept)");
    bot_log("[BOT] memory: way forward %d points (%d new this run, the other player at %d); led %d points myself, cut %d "
            "corners, %d points failed\n", s_prog_n, s_run_prog, s_prog_at, s_run_led, s_run_cuts, s_run_lead_fails);
    if (mins > 1.0f && minutes > 1.0f)
        bot_log("[BOT] memory: per 10 minutes this run %.1f stuck and %.1f deaths; the last %d runs averaged %.1f stuck and "
                "%.1f deaths\n", s_run_stucks * 10.0f / minutes, s_run_deaths * 10.0f / minutes, s_hist_n,
                avg_stuck * 10.0f / mins, avg_death * 10.0f / mins);
}

/* a run on this map ends (another map, the menu): learn from how it went, then save */
static void mem_end_run(DWORD now)
{
    float minutes = (now - s_run_t0) / 60000.0f;
    if (!s_mem_map[0]) return;
    mem_report("end of run", now);
    if (!LEARN_ON) return;
    s_mem_minutes += minutes;
    if (minutes >= 1.0f) {
        Hist h = { s_mem_runs, minutes, s_run_deaths, s_run_stucks, s_run_falls };
        if (s_hist_n == MEM_HIST) { memmove(s_hist, s_hist + 1, sizeof s_hist[0] * (MEM_HIST - 1)); s_hist_n--; }
        s_hist[s_hist_n++] = h;
    }
    if (s_mp) {
        /* Slayer (the user, 2026-12-07: "tell them the objective of slayer"): the score is kills, a death only costs
         * the respawn wait. Deaths say nothing about caution here; the campaign's "more careful" had built up to
         * push +0.25 / cover +0.20 on Ivory Tower. Back to none. */
        bot_log("[BOT] memory: slayer match on %s over: %.0f min, %d deaths: deaths are part of slayer, no extra caution (was push %+.2f, cover %+.2f)\n",
                s_mem_map, minutes, s_run_deaths, s_adapt_push, s_adapt_cover);
        s_adapt_push = s_adapt_cover = 0;
        chal_match_end(now, "the map is over");
        wk_reset(now);      /* objective games: "this match" went on for days (77 deaths with the SMG) */
        mem_save();
        return;
    }
    if (minutes >= 3.0f) {
        float rate = s_run_deaths * 10.0f / minutes;       /* deaths per 10 minutes */
        const char *how = "kept its caution";
        if (rate > 2.0f) { s_adapt_push += 0.05f; s_adapt_cover += 0.05f; how = "more careful next time"; }
        else if (rate < 0.5f) { s_adapt_push -= 0.05f; s_adapt_cover -= 0.03f; how = "bolder next time"; }
        s_adapt_push = clampf(s_adapt_push, -0.15f, 0.3f);
        s_adapt_cover = clampf(s_adapt_cover, -0.1f, 0.2f);
        bot_log("[BOT] memory: run %d on %s over: %.0f min, %d deaths, %d falls, %d stuck: %s (push %+.2f, cover %+.2f)\n",
                s_mem_runs, s_mem_map, minutes, s_run_deaths, s_run_falls, s_run_stucks, how, s_adapt_push, s_adapt_cover);
    }
    mem_save();
}

/* the map in play (the scenario path's last part), checked every step: a new one ends the run and loads its memory */
static void mem_check_map(DWORD now)
{
    char path[0x104 + 1], *name;
    uint32_t opt = MEM32(0x4F3218);
    int i;
    if (!s_mem_on) return;
    path[0] = 0;
    if (opt && (MEM32(opt + 8) == 1 || MEM32(opt + 8) == 2)) {   /* campaign or multiplayer */
        for (i = 0; i < 0x104; i++) { path[i] = (char)MEM8(opt + 8 + 0x1C + i); if (!path[i]) break; }
        path[0x104] = 0;
    }
    name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    for (i = 0; name[i]; i++) if (!isalnum((unsigned char)name[i]) && name[i] != '_') name[i] = '_';
    if (strlen(name) > 60) name[60] = 0;
    if (strcmp(name, s_mem_map)) {
        if (s_mem_map[0]) mem_end_run(now);
        s_mem_map[0] = 0;
        if (name[0]) {
            int k, c[SPOT_KINDS] = { 0 };
            mem_load(name);
            s_mem_runs++;
            s_run_t0 = now; s_run_deaths = s_run_falls = s_run_stucks = 0;
            s_run_nodes = s_run_edges = s_run_escapes = s_run_covers = s_run_enemies = s_run_routes = s_run_edge_fails = 0;
            s_run_prog = s_run_led = s_run_cuts = s_run_lead_fails = 0;
            for (k = 0; k < s_spot_n; k++) c[s_spots[k].kind]++;
            bot_log("[BOT] memory: %s, run %d (%.0f min before): %d spots remembered (%d stuck, %d falls, %d deaths, "
                    "%d cover, %d enemy), route map %d points, way forward %d points, caution push %+.2f cover %+.2f%s\n", name, s_mem_runs,
                    s_mem_minutes, s_spot_n, c[SPOT_STUCK], c[SPOT_FALL], c[SPOT_DEATH], c[SPOT_COVER], c[SPOT_ENEMY], s_nav_n, s_prog_n,
                    s_adapt_push, s_adapt_cover, LEARN_ON ? "" : " (learning off)");
            s_mem_dirty = 1;
        }
    }
    if (s_mem_map[0] && s_mem_dirty && now - s_mem_saved_t > 60000) { s_mem_saved_t = now; mem_save(); }
    {
        static DWORD reported;
        if (s_mem_map[0] && now - s_run_t0 > 60000 && now - reported > 300000) { reported = now; mem_report("so far", now); }
    }
}

/* the map's origin exactly: an object the game hasn't placed yet (a weapon respawning reads 0 0 0 for a moment:
 * an ammo spot at 0.0 0.0 0.0 on Zanzibar, 2026-12-08 two test PCs), never a real place */
static int spot_bogus(V3 at) { return fabsf(at.x) < 0.05f && fabsf(at.y) < 0.05f && fabsf(at.z) < 0.05f; }
static void mem_spot(int kind, V3 at)
{
    int i, low = 0;
    float merge = kind == SPOT_ENEMY || kind == SPOT_HSEEN ? 4.0f : kind == SPOT_HKILL || kind == SPOT_TSETUP || kind == SPOT_TALONE || kind == SPOT_BALLHOLD ? 3.0f : kind == SPOT_VSTUCK ? 3.0f : kind == SPOT_COVER || kind == SPOT_TGOOD || kind == SPOT_TBAD ? 2.0f : 1.5f;
    if (!s_mem_map[0] || !LEARN_ON || spot_bogus(at)) return;
    for (i = 0; i < s_spot_n; i++)
        if (s_spots[i].kind == kind && dist3d(v3(s_spots[i].x, s_spots[i].y, s_spots[i].z), at) < merge) {
            Spot *sp = &s_spots[i];
            sp->x = (sp->x * sp->count + at.x) / (sp->count + 1);
            sp->y = (sp->y * sp->count + at.y) / (sp->count + 1);
            sp->z = (sp->z * sp->count + at.z) / (sp->count + 1);
            sp->count++;
            if (kind != SPOT_ENEMY)
                bot_log("[BOT] memory: %s again at %.1f %.1f %.1f (%d times now)\n", s_spot_names[kind], at.x, at.y, at.z, sp->count);
            s_mem_dirty = 1;
            return;
        }
    if (s_spot_n >= MEM_SPOTS) {
        for (i = 1; i < s_spot_n; i++) if (s_spots[i].count < s_spots[low].count) low = i;
        i = low;
    } else i = s_spot_n++;
    s_spots[i].x = at.x; s_spots[i].y = at.y; s_spots[i].z = at.z; s_spots[i].kind = kind; s_spots[i].count = 1;
    s_spots[i].esc = -1;
    if (kind == SPOT_COVER) s_run_covers++;
    if (kind == SPOT_ENEMY) s_run_enemies++;
    bot_log("[BOT] memory: new %s spot at %.1f %.1f %.1f\n", s_spot_names[kind], at.x, at.y, at.z);
    s_mem_dirty = 1;
}

/* a death spot seen twice within 8: be careful here (pushes later) */
static int mem_danger(V3 me)
{
    int i;
    for (i = 0; i < s_spot_n; i++)
        if (s_spots[i].kind == SPOT_DEATH && s_spots[i].count >= 2 && dist2d(v3(s_spots[i].x, s_spots[i].y, s_spots[i].z), me) < 8.0f &&
            fabsf(s_spots[i].z - me.z) < 3.0f)
            return 1;
    return 0;
}

/* steer the walk direction round remembered trouble just ahead: fall spots (unless the leader went down there) and
 * stuck spots seen twice */
static int ng_near(V3 at, float r, float dz); static int ng_on(void);
static DWORD s_brd_t;      /* multiplayer: beside a vehicle it is getting into */
/* multiplayer: a step this way stays on the scanned floor, or comes down on floor with floor round it. A bot drifts 1.5 a second
 * sideways in the air and can't steer there: off Lockout's middle floor it met the rim of the narrow one below, and slid into the pit
 * (replayed 2026-12-30: 12 of 12 falls caught at the step, 0 of 8,417 walking steps held up) */
static int step_lands(V3 me, float cx, float cy)
{
    static const float hh[6] = { 1.5f, 2.5f, 3.5f, 5.0f, 7.0f, 9.0f };
    int k, h;
    for (k = 1; k <= 2; k++) {
        float d = 0.4f * k;
        if (ng_near(v3(me.x + cx * d, me.y + cy * d, me.z), 0.38f, 1.0f) >= 0) continue;
        for (h = 0; h < 6; h++) {
            float l = d - 0.1f + 1.5f * sqrtf(hh[h] / 2.75f), px = me.x + cx * l, py = me.y + cy * l, z = me.z - hh[h] - 1.0f;
            if (ng_near(v3(px, py, me.z - hh[h]), 0.38f, 0.8f) < 0) continue;
            return ng_near(v3(px + cx * 0.5f, py + cy * 0.5f, z), 0.38f, 2.5f) >= 0 && ng_near(v3(px - cy * 0.5f, py + cx * 0.5f, z), 0.38f, 2.5f) >= 0 &&
                   ng_near(v3(px + cy * 0.5f, py - cx * 0.5f, z), 0.38f, 2.5f) >= 0;
        }
        return 0;
    }
    return 1;
}
static void mem_steer(V3 *move, V3 me, V3 lead, int have_lead, DWORD now)
{
    static DWORD said;
    float len = sqrtf(move->x * move->x + move->y * move->y), dx, dy;
    int i;
    if (len < 0.001f) return;
    dx = move->x / len; dy = move->y / len;
    for (i = 0; i < s_spot_n; i++) {
        Spot *sp = &s_spots[i];
        float vx, vy, along, lat;
        if (!(sp->kind == SPOT_FALL || (sp->kind == SPOT_STUCK && sp->count >= 2))) continue;
        /* a stuck spot right at the weapon it's getting (2026-12-07 auto153: a rocket launcher lay on a 14-times stuck
         * spot and Rook was steered off it until it gave up) */
        if (sp->kind == SPOT_STUCK && s_brd_t && now - s_brd_t < 200) continue;      /* a wedged vehicle's mark beside the next one's seat (2026-12-28: stood 1.3 from a Ghost's seat, all four tries) */
        if (sp->kind == SPOT_STUCK && s_pick_on && dist2d(v3(sp->x, sp->y, 0), v3(s_pick_at.x, s_pick_at.y, 0)) < 2.0f) continue;
        /* its own floor only: stuck spots on the floor under The Arbiter's walkway (1.5 below) pushed the bot off the
         * stairs and the walkway above them (auto109, 2026-12-06) */
        if (fabsf(sp->z - me.z) > (sp->kind == SPOT_STUCK ? 0.6f : 1.5f)) continue;
        if (sp->kind == SPOT_FALL && have_lead && lead.z < sp->z - 1.5f && dist2d(lead, v3(sp->x, sp->y, sp->z)) < 8.0f) continue;
        vx = sp->x - me.x; vy = sp->y - me.y;
        along = vx * dx + vy * dy;
        lat = vx * dy - vy * dx;                         /* + : the spot is to the right */
        if (along > 0.2f && along < 2.5f && fabsf(lat) < 1.2f) {
            float push = (1.2f - fabsf(lat)) * 1.5f, side = lat >= 0.0f ? -1.0f : 1.0f;   /* go to the other side */
            if (s_solo && sp->kind == SPOT_FALL && ng_on()) {      /* the floor map knows the edges: a push aside only onto floor. Oracle's cable room (2026-12-28): pushed
                 * off the other side of the walkway, which made one more spot to be pushed off by: 5 falls in 2 minutes */
                float nx = dx + dy * side * push, ny = dy - dx * side * push, nl = sqrtf(nx * nx + ny * ny); int q, ahead = 1, aside = nl > 0.01f;
                for (q = 1; q <= 3; q++) {
                    if (ng_near(v3(me.x + dx * 0.5f * q, me.y + dy * 0.5f * q, me.z), 0.4f, 0.9f) < 0) ahead = 0;
                    if (aside && ng_near(v3(me.x + nx / nl * 0.5f * q, me.y + ny / nl * 0.5f * q, me.z), 0.4f, 0.9f) < 0) aside = 0;
                }
                if (ahead || !aside) continue;
            }
            /* the right of (dx, dy) is (dy, -dx) */
            move->x = dx + dy * side * push;
            move->y = dy - dx * side * push;
            if (now - said > 3000) {
                said = now;
                bot_log("[BOT] memory: steering round a %s spot (%d times) at %.1f %.1f\n", s_spot_names[sp->kind], sp->count, sp->x, sp->y);
            }
            return;
        }
    }
}

/* the stuck spot under the bot (within 1.5): what got it out last time, or -1 */
static int mem_escape(V3 me)
{
    int i, best = -1;
    float bd = 1.5f;
    if (!s_mem_on) return -1;
    for (i = 0; i < s_spot_n; i++)
        if (s_spots[i].kind == SPOT_STUCK && s_spots[i].esc >= 0) {
            float d = dist3d(v3(s_spots[i].x, s_spots[i].y, s_spots[i].z), me);
            if (d < bd) { bd = d; best = i; }
        }
    return best >= 0 ? s_spots[best].esc : -1;
}
/* an unstick move got it moving again at `at`: remember it for that stuck spot */
static void mem_escape_worked(V3 at, int k)
{
    static const char *what[4] = { "a jump forward", "a jump right", "a jump left", "backing up" };
    int i, best = -1;
    float bd = 1.5f;
    if (!s_mem_map[0] || !LEARN_ON) return;
    for (i = 0; i < s_spot_n; i++)
        if (s_spots[i].kind == SPOT_STUCK) {
            float d = dist3d(v3(s_spots[i].x, s_spots[i].y, s_spots[i].z), at);
            if (d < bd) { bd = d; best = i; }
        }
    if (best < 0 || s_spots[best].esc == k) return;
    s_spots[best].esc = k;
    s_run_escapes++; s_mem_dirty = 1;
    bot_log("[BOT] memory: %s got me out at %.1f %.1f: trying it first there next time\n", what[k], at.x, at.y);
}
/* a cover spot it hid at before and came back from: within 10, on this floor, and farther from the threat than it is
 * (by 3+); the one used most */
static int mem_cover(V3 me, V3 threat, float now_d)
{
    int i, best = -1;
    if (!s_mem_on) return -1;
    for (i = 0; i < s_spot_n; i++) {
        Spot *sp = &s_spots[i];
        V3 p;
        if (sp->kind != SPOT_COVER) continue;
        p = v3(sp->x, sp->y, sp->z);
        if (dist2d(p, me) > 10.0f || fabsf(sp->z - me.z) > 1.5f || dist2d(p, threat) < now_d + 3.0f) continue;
        if (best < 0 || sp->count > s_spots[best].count ||
            (sp->count == s_spots[best].count && dist2d(p, me) < dist2d(v3(s_spots[best].x, s_spots[best].y, 0), me))) best = i;
    }
    return best;
}
/* idle: the way enemies came from before (an enemy spot seen twice, within 25): its yaw */
static int mem_watch(V3 me, float *yaw)
{
    int i, best = -1;
    float bd = 25.0f;
    if (!s_mem_on) return 0;
    for (i = 0; i < s_spot_n; i++) {
        Spot *sp = &s_spots[i];
        float d;
        /* with humans in the match: where a human killed a bot from counts double (they come back to it) */
        if (!(sp->kind == SPOT_ENEMY && sp->count >= 2) && !(s_vh_humans && sp->kind == SPOT_HKILL)) continue;
        if (fabsf(sp->z - me.z) > 4.0f) continue;
        d = dist2d(v3(sp->x, sp->y, sp->z), me);
        if (d <= 3.0f) continue;
        if (sp->kind == SPOT_HKILL) d *= 0.5f;
        if (d < bd) { bd = d; best = i; }
    }
    if (best < 0) return 0;
    *yaw = atan2f(s_spots[best].y - me.y, s_spots[best].x - me.x);
    return 1;
}

/* the objective game engine's globals: king of the hill's at 0x52D8A0, territories' at 0x52D8A4 (2026-12-20: Land Grab
 * after Team King read King's pointer, still set from the game before; Land Grab on its own left 0x52D8A0 empty and
 * nobody's score could be read). 0: none. */
static uint32_t ob_engine_globals(void)
{
    /* 2026-12-20: each engine has its own pointer (slayer 0x52D898, king 0x52D8A0, territories 0x52D8A4), all to the
     * same block; CTF, oddball and assault never scored for the bots. Its own engine's first, else any one set */
    static const uint32_t at[10] = { 0, 0x52D894, 0x52D898, 0x52D89C, 0x52D8A0, 0x52D8A8, 0, 0, 0x52D8A4, 0x52D8AC };
    uint32_t go = MEM32(0x4F3218), e = go ? MEM32(go + 0x180) : 0, p = e < 10 && at[e] ? MEM32(at[e]) : 0, a;
    if (p >= 0x80000000u && p < 0x84000000u) return p;
    for (a = 0x52D890; a <= 0x52D8AC; a += 4) { p = MEM32(a); if (p >= 0x80000000u && p < 0x84000000u) return p; }
    return 0;
}
/* ---- route map ---- */
static int nav_find(V3 p, float r, float dzmax)
{
    int i, best = -1;
    float bd = r;
    for (i = 0; i < s_nav_n; i++) {
        float dz = fabsf(s_nav[i].z - p.z), d;
        if (dz > dzmax) continue;
        d = dist3d(v3(s_nav[i].x, s_nav[i].y, s_nav[i].z), p);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}
#if 1   /* every bot: does nothing on a map without a .nav file */
/* the same, but only points with a floor under them: a goal in the air has no way to it, and it walked straight at the
 * drop instead (Lockout's middle floor, 200 of 226 stuck in 40 min) */
static int nav_find_floor(V3 p, float r, float dzmax)
{
    int i, best = -1;
    float bd = r;
    for (i = 0; i < s_nav_n; i++) {
        float d;
        if (s_nav_air[i].air == 2 || fabsf(s_nav[i].z - p.z) > dzmax) continue;
        d = dist3d(v3(s_nav[i].x, s_nav[i].y, s_nav[i].z), p);
        if (d < bd) { bd = d; best = i; }
    }
    return best >= 0 ? best : nav_find(p, r, dzmax);
}
static int s_run_n;
static int s_all_dry;      /* every weapon empty */
static int s_crowd;             /* campaign: enemies in view within 16 */
static int s_nav_nearest;       /* nav_path: the point nearest to the goal that it could get to */
#else
#define nav_find_floor nav_find
#endif
static void nav_link(int a, int b)
{
    int k;
    if (a < 0 || b < 0 || a == b) return;
    if (!nav_link_ok(a, b)) { nav_bad_link("learn", a, b, a, b); return; }
    for (k = 0; k < s_nav[a].n; k++) if (s_nav[a].nb[k] == b) return;
    if (s_nav[a].n >= NAV_NB || s_nav[b].n >= NAV_NB) return;
    s_nav[a].nb[s_nav[a].n] = (int16_t)b; s_nav[a].fail[s_nav[a].n++] = 0;
    s_nav[b].nb[s_nav[b].n] = (int16_t)a; s_nav[b].fail[s_nav[b].n++] = 0;
    s_run_edges++; s_mem_dirty = 1;
}
/* a point someone just stood on (on foot): the node there (new one when none within 1.2), linked to the last one when
 * they walked straight from it (under 4 away, under 1.5 up or down) */
static void nav_learn(int *prev, V3 p)
{
    int i;
    if (!s_mem_map[0] || !s_mem_on) { *prev = -1; return; }
#if 1   /* every bot: does nothing on a map without a .nav file */
    if (s_nav_fixed) { *prev = -1; return; }
#endif
    i = nav_find(p, 1.2f, 0.9f);
    if (i < 0) {
        if (!LEARN_ON || s_nav_n >= NAV_MAX) { *prev = -1; return; }
        i = s_nav_n++;
        memset(&s_nav[i], 0, sizeof s_nav[0]);
        s_nav[i].x = p.x; s_nav[i].y = p.y; s_nav[i].z = p.z;
        s_run_nodes++; s_mem_dirty = 1;
    }
    if (*prev >= 0 && *prev != i && LEARN_ON) {
        NavNode *a = &s_nav[*prev];
        if (dist2d(v3(a->x, a->y, 0), v3(p.x, p.y, 0)) < 4.0f && fabsf(a->z - s_nav[i].z) < 1.5f) {
            int k;
            nav_link(*prev, i);
            /* walked: one failure less, that way only (failures never went away: 2026-12-23) */
            for (k = 0; k < a->n; k++) if (a->nb[k] == i && a->fail[k]) { a->fail[k]--; s_mem_dirty = 1; }
        }
    }
    *prev = i;
}
static void nav_edge_fail(int a, int b)
{
    int k, side;
    if (DMK && GetTickCount() - s_ng_follow_t < 500) { ng_stuck(GetTickCount()); return; }
    if (a < 0 || b < 0 || !LEARN_ON) return;
    for (side = 0; side < 2; side++) {
        int x = side ? b : a, y = side ? a : b;
        for (k = 0; k < s_nav[x].n; k++)
            if (s_nav[x].nb[k] == y && s_nav[x].fail[k] < 9) s_nav[x].fail[k]++;
    }
    s_run_edge_fails++; s_mem_dirty = 1;
    bot_log("[BOT] memory: got stuck on the route link %d-%d (%.1f %.1f): used less from now on\n", a, b, s_nav[b].x, s_nav[b].y);
}
/* A* from node a to node b over links failed under 3 times (cost: length + 6 per failure); the route goes to s_route */
#define ROUTE_MAX NAV_MAX   /* was 256: far route-map goals (270 from the Outskirts start) had no path (auto101) */
static int16_t s_route[ROUTE_MAX];
#if 1   /* every bot: does nothing on a map without a .nav file */
static int16_t s_route_j[ROUTE_MAX], s_from_j[NAV_MAX];     /* the jump that leads to this step, or -1 */
#endif
static int s_route_n, s_route_pos, s_route_a = -1, s_route_b = -1, s_route_used, s_route_was;   /* was: used last tick */
static V3 s_route_goal;
static DWORD s_route_t, s_follow_route_until;
static int s_nav_carry;   /* carrying the flag or bomb: routes go round the places it keeps dying (s_nav_pen) */
static float s_nav_pen[NAV_MAX];
static int s_nav_any;     /* links failed 3 times too, at their cost: only when there is no other way */
/* can a learned link be walked that way? Someone falling or jumping off a ledge leaves points in the air, linked both
 * ways, and routes went up them (2026-12-23 Ivory Tower: 1.4 up from the floor under a balcony; the bots never got to
 * the flag on 12 of 23 maps). Level or up: the floor has to be there all along the line, within 0.38 of it, every half
 * unit. Down is always fine. Game thread, a few links a tick; checked again when a point or link changes. */
static struct { float x, y, z; int16_t nb[NAV_NB]; uint8_t v[NAV_NB]; } s_lk[NAV_MAX];   /* v: 0 not checked, 1 fine, 2 no */
static void nav_link_check(void)
{
    static int at, bad, seen, said_n;
    int left = 60, looked = 0, n = s_nav_n;
    if (n < 2 || n > NAV_MAX) return;
    while (left > 0 && looked++ < 200) {
        NavNode q;
        int k;
        if (at >= n) {
            if (seen > 200 && n != said_n) { said_n = n; bot_log("[BOT] route: %d links checked, %d can't be walked that way (no floor under them)\n", seen, bad); }
            at = 0; bad = seen = 0;
        }
        q = s_nav[at];
        if (s_lk[at].x != q.x || s_lk[at].y != q.y || s_lk[at].z != q.z) {
            memset(&s_lk[at], 0, sizeof s_lk[at]);
            s_lk[at].x = q.x; s_lk[at].y = q.y; s_lk[at].z = q.z;
        }
        for (k = 0; k < q.n && k < NAV_NB; k++) {
            int b = q.nb[k], i, m;
            NavNode o;
            float h;
            if (b < 0 || b >= n) continue;
            if (s_lk[at].nb[k] != b) { s_lk[at].nb[k] = (int16_t)b; s_lk[at].v[k] = 0; }
            seen++;
            if (!s_lk[at].v[k]) {
                o = s_nav[b];
                s_lk[at].v[k] = 1;
                h = dist2d(v3(q.x, q.y, 0), v3(o.x, o.y, 0));
                m = (int)(h / 0.5f);
                if (o.z - q.z > -0.3f && m >= 1)
                    for (i = 1; i <= m; i++) {
                        float f = (float)i / (m + 1), x = q.x + (o.x - q.x) * f, y = q.y + (o.y - q.y) * f, z = q.z + (o.z - q.z) * f;
                        left--;
                        if (ray_test(NONE_IDX, NONE_IDX, v3(x, y, z + 0.38f), v3(x, y, z - 0.38f), 0x0084000Du)) { s_lk[at].v[k] = 2; break; }
                    }
            }
            if (s_lk[at].v[k] == 2) bad++;
        }
        at++;
    }
}
/* 2026-12-29: a bot that fell into a pit left a chain of points in the air, one about 1 under the other, and each link of it
 * is short enough to pass for a walk down: on Lockout 1,236 of 3,239 points and on Ascension 612 of 2,757 led off a fall of
 * over 4, the bots followed them over the edge, and each fall made more of them (falls a match on Ascension: 0, 7, 16).
 * Multiplayer, with the floor scanned: such a point that has no scanned floor is air. Again when the points change. */
extern int g_h2_ng_gen;      /* h2_nav_grid.inc */
static uint8_t s_nav_sky[NAV_MAX];
static int s_nav_sky_n;
static int nav_steep(int a, int b)      /* straight down, not a slope */
{
    float dz = s_nav[a].z - s_nav[b].z;
    return dz > 0.6f && dist2d(v3(s_nav[a].x, s_nav[a].y, 0), v3(s_nav[b].x, s_nav[b].y, 0)) < dz * 1.2f;
}
static void nav_pit_check(DWORD now)
{
    static float dep[NAV_MAX];
    static int was_n = -1, was_gen = -1;
    static DWORD was_t;
    static char was_map[64];
    int i, k, go = 1, turn, n = s_nav_n;
    if (!s_mp || !ng_on()) { if (s_nav_sky_n) { memset(s_nav_sky, 0, sizeof s_nav_sky); s_nav_sky_n = 0; } was_n = -1; return; }
    if (n > NAV_MAX || (n == was_n && g_h2_ng_gen == was_gen && !strcmp(was_map, s_mem_map)) || (was_n >= 0 && now - was_t < 5000 && !strcmp(was_map, s_mem_map))) return;
    was_n = n; was_gen = g_h2_ng_gen; was_t = now; snprintf(was_map, sizeof was_map, "%s", s_mem_map);
    memset(dep, 0, sizeof dep); memset(s_nav_sky, 0, sizeof s_nav_sky); s_nav_sky_n = 0;
    for (turn = 0; go && turn < 40; turn++)
        for (go = 0, i = 0; i < n; i++)
            for (k = 0; k < s_nav[i].n; k++) {
                int b = s_nav[i].nb[k];
                float d;
                if (b < 0 || b >= n || !nav_steep(i, b)) continue;
                d = dep[b] + s_nav[i].z - s_nav[b].z;
                if (d > dep[i] + 0.01f) { dep[i] = d; go = 1; }
            }
    for (i = 0; i < n; i++) if (dep[i] > 4.0f) s_nav_sky[i] = 1;
    for (go = 1, turn = 0; go && turn < 40; turn++)      /* ...and what is under them on the way down */
        for (go = 0, i = 0; i < n; i++)
            if (s_nav_sky[i]) for (k = 0; k < s_nav[i].n; k++) {
                int b = s_nav[i].nb[k];
                if (b >= 0 && b < n && !s_nav_sky[b] && nav_steep(i, b)) { s_nav_sky[b] = 1; go = 1; }
            }
    for (i = 0; i < n; i++) if (s_nav_sky[i]) {
        if (ng_near(v3(s_nav[i].x, s_nav[i].y, s_nav[i].z), 0.7f, 0.6f) >= 0) s_nav_sky[i] = 0; else s_nav_sky_n++;
    }
    bot_log("[BOT] route: %d of %d points are in the air of a deep fall: not used\n", s_nav_sky_n, n);
}
static int nav_path(int a, int b)
{
    static float g[NAV_MAX];
    static int16_t from[NAV_MAX], heap[NAV_MAX * NAV_NB];
    static float key[NAV_MAX * NAV_NB];
    static uint8_t closed[NAV_MAX];
    int hn = 0, i, n, cur, steps = 0;
    V3 goal = v3(s_nav[b].x, s_nav[b].y, s_nav[b].z);
    for (i = 0; i < s_nav_n; i++) { g[i] = 1e30f; from[i] = -1; closed[i] = 0; }
#if 1   /* every bot: does nothing on a map without a .nav file */
    float near_d = 1e30f;
    s_nav_nearest = -1;
#endif
    if (s_nav_carry) {
        /* 2026-12-20 4v4 CTF on Midship: every carry died in the middle, where the map memory had 28 deaths on one
         * spot: a carrier has no gun, so each death near a point costs 3 (up to 40 a point; 1.5 and 15 still took the
         * middle) */
        int q;
        for (i = 0; i < s_nav_n; i++) {
            float pen = 0;
            for (q = 0; q < s_spot_n; q++)
                if (s_spots[q].kind == SPOT_DEATH && fabsf(s_spots[q].z - s_nav[i].z) < 2.0f &&
                    dist2d(v3(s_spots[q].x, s_spots[q].y, 0), v3(s_nav[i].x, s_nav[i].y, 0)) < 3.0f) pen += 3.0f * s_spots[q].count;
            /* scaled by the route option this carry tries (learned per map: 0, 1 or 2 times) */
            pen *= (float)s_obl_route;
            s_nav_pen[i] = pen < 40.0f * s_obl_route ? pen : 40.0f * s_obl_route;
        }
    }
    g[a] = 0; heap[hn] = (int16_t)a; key[hn++] = dist3d(v3(s_nav[a].x, s_nav[a].y, s_nav[a].z), goal);
    while (hn > 0) {
        /* pop the smallest key */
        int c = 0, k;
        cur = heap[0];
        hn--; heap[0] = heap[hn]; key[0] = key[hn];
        for (;;) {
            int l = c * 2 + 1, rr = l + 1, m = c;
            if (l < hn && key[l] < key[m]) m = l;
            if (rr < hn && key[rr] < key[m]) m = rr;
            if (m == c) break;
            { int16_t th = heap[c]; float tk = key[c]; heap[c] = heap[m]; key[c] = key[m]; heap[m] = th; key[m] = tk; }
            c = m;
        }
        if (closed[cur]) continue;
        closed[cur] = 1;
#if 1   /* every bot: does nothing on a map without a .nav file */
        if (s_nav_air[cur].air != 2) {
            float d = dist3d(v3(s_nav[cur].x, s_nav[cur].y, s_nav[cur].z), goal);
            if (d < near_d) { near_d = d; s_nav_nearest = cur; }
        }
#endif
        if (cur == b || ++steps > NAV_MAX) break;
        for (k = 0; k < s_nav[cur].n; k++) {
            int nb = s_nav[cur].nb[k];
            float cost;
            if ((s_nav[cur].fail[k] >= 3 && !s_nav_any) || closed[nb]) continue;
            if (s_nav_sky_n && s_nav_sky[nb]) continue;
            if (s_mp && !NAVMAP && !s_nav_any && s_lk[cur].nb[k] == nb && s_lk[cur].v[k] == 2) continue;
            {   /* links are learned both ways, but a drop off a ledge can't be walked back up: no climbing a ledge
                 * (over 0.6 up and steeper than 0.7 up per 1 across; stairs climb in small steps between nodes). The
                 * Arbiter's walkway at 71.5 over the floor at 70.0 kept both bots walking into its side (auto108,
                 * 2026-12-06); checked on the learned map: every leg of the way forward still routes, via the side stairs */
                float rise = s_nav[nb].z - s_nav[cur].z;
#if 1   /* every bot: does nothing on a map without a .nav file */
                if (!s_nav_fixed && rise > 0.1f && (s_nav_air[nb].air == 2 || s_nav_air[cur].air == 2)) continue;
#endif
#if 1   /* every bot: does nothing on a map without a .nav file */
                if (!s_nav_fixed)       /* its links were all walked */
#endif
                if (rise > 0.6f && rise > 0.7f * dist2d(v3(s_nav[cur].x, s_nav[cur].y, 0), v3(s_nav[nb].x, s_nav[nb].y, 0))) {
                    static int said;
                    if (said < 20) { said++; bot_log("[BOT] route: link %d-%d climbs %.1f (a ledge, dropped off once): not used going up\n", cur, nb, rise); }
                    continue;
                }
            }
            cost = g[cur] + dist3d(v3(s_nav[cur].x, s_nav[cur].y, s_nav[cur].z), v3(s_nav[nb].x, s_nav[nb].y, s_nav[nb].z)) +
                   6.0f * s_nav[cur].fail[k] + (s_nav_carry ? s_nav_pen[nb] : 0.0f);
#if 1   /* every bot: does nothing on a map without a .nav file */
            /* a jump someone made (through the air, or up a ledge): the way round on foot first, when there is one */
            if (s_nav_air[nb].air == 2) cost += 8.0f;
            if (BOT_RM && !s_nav_fixed && s_nav[nb].z - s_nav[cur].z > 0.5f) cost += 4.0f;
#endif
            /* carrying: a steep step up (over 0.5 up, steeper than 1 in 2) is a jump someone made; a ramp is surer
             * (2026-12-20 Midship: carriers kept trying the jumps up to the blue flag and died at their foot) */
            if (s_nav_carry && s_nav[nb].z - s_nav[cur].z > 0.5f && s_nav[nb].z - s_nav[cur].z > 0.5f * dist2d(v3(s_nav[cur].x, s_nav[cur].y, 0), v3(s_nav[nb].x, s_nav[nb].y, 0))) cost += 20.0f * s_obl_route;
            if (cost < g[nb] && hn < NAV_MAX * NAV_NB) {
                int c2 = hn;
                g[nb] = cost; from[nb] = (int16_t)cur;
#if 1   /* every bot: does nothing on a map without a .nav file */
                s_from_j[nb] = -1;
#endif
                heap[hn] = (int16_t)nb; key[hn++] = cost + dist3d(v3(s_nav[nb].x, s_nav[nb].y, s_nav[nb].z), goal);
                while (c2 > 0 && key[(c2 - 1) / 2] > key[c2]) {
                    int pp = (c2 - 1) / 2;
                    int16_t th = heap[c2]; float tk = key[c2]; heap[c2] = heap[pp]; key[c2] = key[pp]; heap[pp] = th; key[pp] = tk;
                    c2 = pp;
                }
            }
        }
#if 1   /* every bot: does nothing on a map without a .nav file */
        for (k = 0; k < s_jl_n; k++) {
            int nb = s_jl[k].nb;
            float cost;
            if (s_jl[k].na != cur || closed[nb] || s_jl[k].fail >= 3) continue;
            cost = g[cur] + dist3d(s_jl[k].a, s_jl[k].b) + 1.5f + 6.0f * s_jl[k].fail;
            if (cost < g[nb] && hn < NAV_MAX * NAV_NB) {
                int c2 = hn;
                g[nb] = cost; from[nb] = (int16_t)cur; s_from_j[nb] = (int16_t)k;
                heap[hn] = (int16_t)nb; key[hn++] = cost + dist3d(v3(s_nav[nb].x, s_nav[nb].y, s_nav[nb].z), goal);
                while (c2 > 0 && key[(c2 - 1) / 2] > key[c2]) {
                    int pp = (c2 - 1) / 2;
                    int16_t th = heap[c2]; float tk = key[c2]; heap[c2] = heap[pp]; key[c2] = key[pp]; heap[pp] = th; key[pp] = tk;
                    c2 = pp;
                }
            }
        }
#endif
    }
    if (!closed[b]) return 0;
    for (n = 0, i = b; i >= 0 && n < ROUTE_MAX; i = from[i]) s_route[n++] = (int16_t)i;
    if (i >= 0) return 0;                                   /* longer than ROUTE_MAX */
    for (i = 0; i < n / 2; i++) { int16_t t = s_route[i]; s_route[i] = s_route[n - 1 - i]; s_route[n - 1 - i] = t; }
#if 1   /* every bot: does nothing on a map without a .nav file */
    for (i = 0; i < n; i++) s_route_j[i] = i ? s_from_j[s_route[i]] : -1;
#endif
    return n;
}
#include "h2_nav_grid.inc"
/* the next point to walk to on a learned route from `me` toward `goal` (re-planned every 1.5 s or when the goal moves
 * 2.5); 0 when the route map has no way there */
static int nav_next(V3 me, V3 goal, DWORD now, V3 *wp)
{
    int i;
    if (ng_on() && (i = ng_next(me, goal, now, wp)) >= 0) return i;
    if (!s_mem_on || s_nav_n < 2) return 0;
    nav_pit_check(now);
    if (!s_route_n || now - s_route_t > 1500 || dist3d(goal, s_route_goal) > 2.5f) {
        int a = nav_find_floor(me, 3.0f, 0.9f), b = nav_find_floor(goal, 5.0f, 2.5f);   /* start on its own floor first */
        if (a < 0) a = nav_find(me, 3.0f, 1.5f);
        s_route_t = now; s_route_goal = goal; s_route_pos = 0;
        s_route_n = a >= 0 && b >= 0 && a != b ? nav_path(a, b) : 0;
        if (s_mp && !NAVMAP && !s_route_n && a >= 0 && b >= 0 && a != b) {
            /* 2026-12-23 Beaver Creek: 15% of the links were dropped and nothing joined the two bases any more */
            static DWORD said;
            s_nav_any = 1; s_route_n = nav_path(a, b); s_nav_any = 0;
            if (s_route_n && now - said > 10000) { said = now; bot_log("[BOT] route: only over links that failed before (%d points): trying them again\n", s_route_n); }
        }
#if 1   /* every bot: does nothing on a map without a .nav file */
        if (NAVMAP && !s_route_n && a >= 0 && b >= 0 && a != b) {     /* no way there: as near as it can get, not a straight line */
            static DWORD said;
            int c = s_nav_nearest;
            if (c >= 0 && c != a) s_route_n = nav_path(a, c);
            if (now - said > 3000) { said = now; bot_log("[BOT] route: no way from %d to %d: %s %d\n", a, b, s_route_n ? "going as near as I can," : "nothing nearer than here,", c); }
        }
#endif
        if (s_route_n) {
            static DWORD said;
            s_run_routes++;
            if (now - said > 5000) {
                int r, m = s_route_n < 5 ? s_route_n : 5;
                char buf[200]; size_t o = 0;
                said = now;
                for (r = 0; r < m && o < sizeof buf - 30; r++) {
                    int nd = s_route[r];
                    o += (size_t)snprintf(buf + o, sizeof buf - o, " %d(%.1f %.1f %.1f)", nd, s_nav[nd].x, s_nav[nd].y, s_nav[nd].z);
                }
                bot_log("[BOT] route: %d learned points to %.1f %.1f; first:%s\n", s_route_n, goal.x, goal.y, buf);
            }
        }
    }
    if (!s_route_n) return 0;
#if 1   /* every bot: does nothing on a map without a .nav file */
    {   /* not past a jump: it is made from its own take-off point */
        int js = s_route_pos > 0 ? s_route_pos : 1;
        while (js < s_route_n && s_route_j[js] < 0) js++;
        for (i = js - 1; i >= s_route_pos; i--) {
            NavNode *q = &s_nav[s_route[i]];
            if (dist2d(v3(q->x, q->y, 0), v3(me.x, me.y, 0)) < (s_nav_fixed ? 0.45f : 1.0f) && fabsf(q->z - me.z) < (s_nav_fixed ? 0.6f : 1.2f) && (!NAVMAP || q->z - me.z < 0.5f)) { s_route_pos = i + 1; break; }
        }
        if (js < s_route_n && s_route_pos == js && s_jp < 0 && now - s_visible_t > 400) {
            JumpL *j = &s_jl[s_route_j[js]];
            s_jp = s_route_j[js]; s_jp_phase = 0; s_jp_tries = 0; s_jp_t = now;
            bot_log("[BOT] jump: %s from %.1f %.1f %.1f to %.1f %.1f %.1f\n", j->kind ? "going to jump" : "dropping", j->a.x, j->a.y, j->a.z, j->b.x, j->b.y, j->b.z);
        }
    }
    for (i = -1; i >= s_route_pos; i--) {
#else
    /* the farthest route point already within reach (under 1.0, same floor): go past it */
    for (i = s_route_n - 1; i >= s_route_pos; i--) {
#endif
        NavNode *q = &s_nav[s_route[i]];
#ifdef H2_BOT_REMOTE
        /* a point on the ledge above is not reached from under it (Lockout -2 6.3 -13.4: it turned back there for ever) */
        if (q->z - me.z > 0.5f) continue;
#endif
        if (dist2d(v3(q->x, q->y, 0), v3(me.x, me.y, 0)) < 1.0f && fabsf(q->z - me.z) < 1.2f) { s_route_pos = i + 1; break; }
    }
    if (s_route_pos >= s_route_n) return 0;                /* at the end: straight on from here */
    s_route_a = s_route_pos > 0 ? s_route[s_route_pos - 1] : nav_find(me, 3.0f, 1.5f);
    s_route_b = s_route[s_route_pos];
    *wp = v3(s_nav[s_route_b].x, s_nav[s_route_b].y, s_nav[s_route_b].z);
    return 1;
}
#if 1   /* every bot: does nothing on a map without a .nav file */
static DWORD s_route_jump_until;
/* making the jump s_jp: 0 to the run-up point, 1 the run-up, 2 in the air */
static void jump_step(V3 me, int fighting, DWORD now, V3 *move, int *moving)
{
    JumpL *j = &s_jl[s_jp];
    float dx = j->b.x - j->a.x, dy = j->b.y - j->a.y, d = sqrtf(dx * dx + dy * dy), along, side;
    V3 to;
    DWORD el = now - s_jp_t;
    if (d < 0.01f) d = 0.01f;
    dx /= d; dy /= d;
    along = (j->a.x - me.x) * dx + (j->a.y - me.y) * dy;          /* still to go to the take-off, along the jump */
    side = fabsf((j->a.x - me.x) * dy - (j->a.y - me.y) * dx);
    if (s_jp_phase == 0) {
        if (fighting || fabsf(me.z - j->p.z) > 1.0f || dist2d(me, j->a) > 4.0f) { s_jp = -1; return; }
        if (el > 3500) { if (j->fail < 9) j->fail++; bot_log("[BOT] jump: could not get to its run-up\n"); s_jp = -1; s_route_n = 0; return; }
        to = j->p;
        if (dist2d(me, j->p) < 0.35f || (dist2d(j->p, j->a) < 0.35f && dist2d(me, j->a) < 0.4f)) { s_jp_phase = 1; s_jp_t = now; }
    }
    if (s_jp_phase == 1) {
        s_no_edge_until = now + 200;
        to.x = j->a.x + dx * 0.4f; to.y = j->a.y + dy * 0.4f;
        if (along < 0.2f && side < 0.55f) {
            if (j->kind) s_route_jump_until = now + 180;
            s_jp_phase = 2; s_jp_t = now;
        } else if (now - s_jp_t > 1500) {
            if (++s_jp_tries > 2) { if (j->fail < 9) j->fail++; bot_log("[BOT] jump: missed the take-off point\n"); s_jp = -1; s_route_n = 0; return; }
            s_jp_phase = 0; s_jp_t = now;
        }
    }
    if (s_jp_phase == 2) {
        float left = (j->b.x - me.x) * dx + (j->b.y - me.y) * dy;
        s_no_edge_until = now + 200;
        to = j->b;
        if (left < 0.15f) to = me;      /* over it: let it come down */
        el = now - s_jp_t;
        if (el > 350 && dist2d(me, j->b) < 0.9f && fabsf(me.z - j->b.z) < 0.3f) {
            if (j->done < 250) j->done++;
            if (j->fail) j->fail--;
            bot_log("[BOT] jump: landed (%d times now)\n", j->done);
            s_jp = -1; s_route_n = 0; return;
        }
        if (el > 2200 || me.z < j->b.z - 1.0f) {
            if (j->fail < 9) j->fail++;
            bot_log("[BOT] jump: missed, at %.1f %.1f %.1f (%d misses)\n", me.x, me.y, me.z, j->fail);
            s_jp = -1; s_route_n = 0; return;
        }
    }
    move->x = to.x - me.x; move->y = to.y - me.y; *moving = 1;
    s_unstick_until = 0; s_route_used = 1;
}
#endif
/* can the route map get it near `goal` from here? (plans and keeps the route) */
static int nav_reachable(V3 me, V3 goal, DWORD now)
{
    V3 wp;
    if (ng_on()) return ng_near(me, 2.0f, 1.5f) >= 0 && ng_goal_node(goal) >= 0;     /* all of it was reached from the spawns */
    return nav_next(me, goal, now, &wp);
}

/* ---- the way forward ---- */
static V3 prog_v(int i) { return v3(s_prog[i].x, s_prog[i].y, s_prog[i].z); }
/* the nearest way-forward point in [lo, hi] within r (and dz up or down), or -1 */
static int prog_near(V3 p, int lo, int hi, float r, float dz)
{
    int i, best = -1;
    float bd = r;
    if (lo < 0) lo = 0;
    if (hi > s_prog_n - 1) hi = s_prog_n - 1;
    for (i = lo; i <= hi; i++) {
        float d;
        if (fabsf(s_prog[i].z - p.z) > dz) continue;
        d = dist3d(prog_v(i), p);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}
static void prog_add(V3 p, int veh)
{
    Prog *q;
    if (s_prog_n >= PROG_MAX || !LEARN_ON) return;
    q = &s_prog[s_prog_n];
    memset(q, 0, sizeof *q);
    q->x = p.x; q->y = p.y; q->z = p.z; q->veh = (uint8_t)veh;
    s_prog_at = s_prog_n++;
    s_run_prog++; s_mem_dirty = 1;
    if (veh == 2 || s_prog_n == 1 || s_prog_n % 25 == 0)
        bot_log("[BOT] way forward: point %d at %.1f %.1f %.1f%s\n", s_prog_at, p.x, p.y, p.z,
                veh == 2 ? " (they were moved there: a cutscene or a teleport)" : veh ? " (driven)" : "");
}
/* where the other player is along the way forward; at its far end, new ground they reach extends it */
static void prog_track(V3 p, int veh, DWORD now)
{
    int j;
    if (!s_mem_map[0] || !s_mem_on) return;
    if (s_prog_at < 0) {
        if (!s_prog_n) { prog_add(p, veh); return; }
        j = prog_near(p, 0, s_prog_n - 1, 8.0f, 3.0f);
        if (j >= 0) { s_prog_at = j; bot_log("[BOT] way forward: %d points known, the other player is at point %d\n", s_prog_n, j); }
        return;
    }
    j = prog_near(p, s_prog_at - 60, s_prog_at + 40, 4.0f, 2.5f);
    if (j > s_prog_at) s_prog_at = j;
    else if (j >= 0 && j < s_prog_at - 3 && dist3d(p, prog_v(s_prog_at)) > 15.0f) {
        bot_log("[BOT] way forward: the other player is back at point %d (from %d: a checkpoint revert?)\n", j, s_prog_at);
        s_prog_at = j;
    }
    if (j < 0) {
        float d = dist3d(p, prog_v(s_prog_at));
        if (s_prog_at != s_prog_n - 1) { s_prog_far_t = 0; return; }   /* off the known way in the middle: the route map has it */
        if (d > 4.0f && d < 12.0f && prog_near(p, 0, s_prog_n - 1, 4.0f, 2.5f) < 0) { prog_add(p, veh); s_prog_far_t = 0; }
        else if (d >= 12.0f && prog_near(p, 0, s_prog_n - 1, 6.0f, 3.0f) < 0) {
            /* far from every known point for 5 s: they were put somewhere new (a cutscene) */
            if (!s_prog_far_t) s_prog_far_t = now;
            else if (now - s_prog_far_t > 5000) { prog_add(p, 2); s_prog_far_t = 0; }
        } else s_prog_far_t = 0;
    } else s_prog_far_t = 0;
}
static void lead_stop(const char *why, DWORD now)
{
    if (!s_leading) return;
    s_leading = 0;
    bot_log("[BOT] solo: %s\n", why);
    (void)now;
}
/* the other player idle long enough: start leading from the way-forward point nearest the bot */
static void lead_check(V3 me, V3 lead, uint32_t leader, int lead_rides, DWORD now)
{
    V3 aim = v3_at(leader + 0x15C);
    float dot = aim.x * s_idle_aim.x + aim.y * s_idle_aim.y + aim.z * s_idle_aim.z;
    if (dist3d(lead, s_idle_pos) > 1.5f || dot < 0.97f || !s_idle_t) {
        if (s_leading && s_idle_t) lead_stop("the other player is moving again: back to following", now);
        s_idle_pos = lead; s_idle_aim = aim; s_idle_t = now; s_lead_done = 0;
        return;
    }
    if (s_leading || s_lead_done || SET(S_SOLO) == 0 || s_mode != BOT_AUTO || lead_rides) return;
    if (now - s_idle_t < (DWORD)(SET(S_IDLE) * 1000.0f)) return;
    {
        int j = prog_near(me, s_prog_at - 60, s_prog_at + 40, 30.0f, 4.0f);
        if (j < 0) j = prog_near(me, 0, s_prog_n - 1, 60.0f, 6.0f);
        if (s_prog_n < 2 || j < 0 || j + 1 >= s_prog_n) {
            s_lead_done = 1;
            bot_log("[BOT] solo: the other player is idle, but nobody has gone past here on %s yet (%d points known): "
                    "waiting for them to lead the way\n", s_mem_map[0] ? s_mem_map : "this map", s_prog_n);
            return;
        }
        s_leading = 1; s_lead_i = j + 1; s_lead_i_t = now; s_lead_fails = 0; s_lead_said = 0;
        bot_log("[BOT] solo: the other player has been idle %.0f s: carrying on along the way forward from point %d of %d\n",
                (now - s_idle_t) / 1000.0f, s_lead_i, s_prog_n);
    }
}
/* leading: the next point to walk to (0: stopped). Fights reset the 25 s timer; a later point within reach is a
 * corner cut (the ones between are a detour) */
static int lead_next(V3 me, int fighting, DWORD now, V3 *dest)
{
    int j, hi;
    if (!s_leading) return 0;
    hi = s_lead_i + 10 < s_prog_n - 1 ? s_lead_i + 10 : s_prog_n - 1;
    for (j = hi; j >= s_lead_i; j--)
        if (dist2d(me, prog_v(j)) < 2.0f && fabsf(s_prog[j].z - me.z) < 1.2f) {
            int k;
            if (j > s_lead_i) {
                for (k = s_lead_i; k < j; k++) if (s_prog[k].skip < 60000) s_prog[k].skip++;
                s_run_cuts += j - s_lead_i;
            }
            if (s_prog[j].ok < 60000) s_prog[j].ok++;
            s_run_led += j - s_lead_i + 1;
            s_lead_i = j + 1; s_lead_i_t = now; s_lead_fails = 0; s_mem_dirty = 1;
            break;
        }
    if (s_lead_i >= s_prog_n) {
        s_lead_done = 1;
        lead_stop("this is as far as anyone has got on this map: waiting here for the other player to lead on", now);
        return 0;
    }
    if (s_prog[s_lead_i].veh) {
        s_lead_done = 1;
        lead_stop(s_prog[s_lead_i].veh == 1 ? "the next part was driven: waiting for the other player"
                                           : "the next part starts after a cutscene or teleport: waiting for the other player", now);
        return 0;
    }
    if (fighting) s_lead_i_t = now;
    else if (now - s_lead_i_t > 25000) {
        if (s_prog[s_lead_i].fail < 60000) s_prog[s_lead_i].fail++;
        s_run_lead_fails++; s_lead_fails++; s_mem_dirty = 1;
        bot_log("[BOT] solo: could not reach way-forward point %d (%.1f %.1f %.1f) in 25 s: skipping it\n", s_lead_i,
                s_prog[s_lead_i].x, s_prog[s_lead_i].y, s_prog[s_lead_i].z);
        s_lead_i++; s_lead_i_t = now;
        if (s_lead_fails >= 3) { s_lead_done = 1; lead_stop("lost the way (3 points in a row out of reach): waiting for the other player", now); return 0; }
        if (s_lead_i >= s_prog_n) return 0;
    }
    *dest = prog_v(s_lead_i);
    if (now - s_lead_said > 10000) {
        s_lead_said = now;
        bot_log("[BOT] solo: heading for point %d of %d (%.1f away)\n", s_lead_i, s_prog_n, dist3d(me, *dest));
    }
    return 1;
}


/* ---- lead (the "lead" order: Captain, the bot on the hosting PC, 2026-12-05). The way forward is walked (or driven,
 * where it was driven) from the point nearest the bot to its end, without waiting for the other player to go idle;
 * past its end the bot explores: on along the level's last heading, a new heading every 20 s that brings no new
 * ground. Its own path is recorded as the way forward (prog_track on itself), so each run reaches farther, and the
 * other bot (following it) records the same. It waits when the other player falls far behind, and after getting in
 * a vehicle it gives them a few seconds to get on the gun. ---- */
/* enemy entrances (2026-12-06, Outskirts: the Hunters broke a door open and the way on was through it, but the
 * explorer kept turning): where an enemy was first seen, 6+ away. Exploring, out of a fight, it goes to the newest
 * one from the last 4 min within 45 before trying headings. */
#define ENTR_MAX 8
static struct { V3 at; DWORD t; int done; } s_entr[ENTR_MAX];
static void entr_seen(V3 at, DWORD now)
{
    int i, slot = 0;
    for (i = 0; i < ENTR_MAX; i++) {
        if (s_entr[i].t && dist3d(s_entr[i].at, at) < 4.0f) { if (!s_entr[i].done) s_entr[i].t = now; return; }
        if (s_entr[i].t < s_entr[slot].t) slot = i;
    }
    s_entr[slot].at = at; s_entr[slot].t = now; s_entr[slot].done = 0;
}
static int entr_goal(V3 me, DWORD now, V3 *g)
{
    int i, best = -1;
    for (i = 0; i < ENTR_MAX; i++) {
        if (!s_entr[i].t || s_entr[i].done || now - s_entr[i].t > 240000 || fabsf(s_entr[i].at.z - me.z) > 4.0f) continue;
        if (dist2d(s_entr[i].at, me) < 2.5f) {
            s_entr[i].done = 1;
            bot_log("[BOT] lead: reached where enemies came from (%.1f %.1f): exploring on from here\n", s_entr[i].at.x, s_entr[i].at.y);
            continue;
        }
        if (dist2d(s_entr[i].at, me) > 45.0f) continue;
        if (best < 0 || s_entr[i].t > s_entr[best].t) best = i;
    }
    if (best < 0) return 0;
    *g = s_entr[best].at;
    return 1;
}
/* ---- deathmatch: only what a player could know (2026-12-07, the user: "I don't want the bots to cheat and know more
 * information than a normal would know ... they would have to know from past movement or location of the top player or
 * see them in sight"; "learn the hot spots ... observed same paths taken by player in the live match, or having line
 * of sight"; "knowing the score board is essential ... any player and human can see that"; "observe other players
 * aggressiveness ... to counter it"). Another player's place is known only when:
 *   seen     the game's line-of-sight test is clear and it is in view (within 57 degrees of the aim; under 4: always)
 *   tracker  the motion tracker: within its own range (the HUD data says 8) and moving faster than a crouch walk, or
 *            firing. It shows no height and a player only glances at it: dm_guess (2026-12-25, the user saw the bot aim at
 *            someone through a wall: it was 25 before, three times too far, and to the exact spot)
 *   heard    firing within 45: about where, dm_guess too
 *   memory   the place it was last seen / tracked / heard, for 6 s (it goes to that place, it can't shoot it)
 * The rest of the players are left out of the enemy list. The scoreboard is read: 32-bit at [0x52D898] + 0x20C + player
 * slot * 0x1C (2026-12-07 on a test PC: 24/12/13/5 then 9/3/0/8 live, as on screen; 0x5741D6 + slot * 0x3EC, found first,
 * keeps the last match's result: auto142 played a whole match on the old 25/12/13/5).
 * The plan (the user's Slayer thinking): tight game (all within 2-4): make the fight. Someone 5+ ahead: the others
 * converge on the leader (pads 1 and 3 hunt it, 2 and 4 pick off the others while they're busy); the leader stops
 * engaging, hides with its back to a wall and only takes fights with a clear advantage, and moves when hunted. Under
 * a 3 lead it's tight again. Each player's style is read from what is seen of them (rusher / camper) and countered. */
/* ---- deathmatch weapons (2026-12-07, the user: "I don't want to force the bots to always change weapons but I want
 * them more open to use different weapons"; "they can still decide their strategy of weapons in the game but I want
 * them to explore and probably have a different gameplan if the game isn't working in their favor"). Each bot keeps
 * its own record this match: kills and deaths with each kind of weapon. A different weapon it can see (line of sight,
 * within 15) is tried or not by a roll against how open it is right now: its own curiosity (each bot differs), more
 * when it is behind on the scoreboard, when its weapon keeps getting it killed, or when it has not scored in 2
 * minutes; half when it leads. The weapon's pull: its power, the bot's own record with it, and never having tried it.
 * When it is struggling it goes to a weapon it saw earlier. With two weapons it uses the one that suits the range. ---- */
typedef struct { const char *key, *name; int band; float power; } WKind;   /* band: 0 close, 1 middle, 2 long range */
static const WKind s_wk[] = {
    { "energy_blade", "energy sword", 0, 0.50f }, { "shotgun", "shotgun", 0, 0.40f },
    { "rocket_launcher", "rocket launcher", 1, 0.50f }, { "sniper_rifle", "sniper rifle", 2, 0.50f },
    { "beam_rifle", "beam rifle", 2, 0.50f }, { "battle_rifle", "battle rifle", 2, 0.40f },
    { "covenant_carbine", "carbine", 2, 0.35f }, { "brute_shot", "brute shot", 1, 0.30f },
    { "flak_cannon", "fuel rod gun", 1, 0.40f }, { "needler", "needler", 1, 0.20f },
    { "brute_plasma_rifle", "brute plasma rifle", 0, 0.15f }, { "plasma_rifle", "plasma rifle", 0, 0.15f },
    { "magnum", "magnum", 1, 0.15f }, { "plasma_pistol", "plasma pistol", 1, 0.10f },
    { "sentinel_beam", "sentinel beam", 1, 0.20f }, { "smg", "SMG", 0, 0.10f },
};
#define WK_N ((int)(sizeof s_wk / sizeof s_wk[0]))
static float s_wrec_k[WK_N], s_wrec_d[WK_N];   /* kills / deaths with each kind on this map in matches before (x0.9 a match) */
static int s_wk_kills[WK_N], s_wk_deaths[WK_N];
static int wk_single(int k)      /* one shot a pull */
{
    static const char *n[] = { "magnum", "plasma_pistol", "covenant_carbine", "sniper_rifle", "beam_rifle", "battle_rifle", "brute_shot" };
    int i;
    for (i = 0; k >= 0 && i < 7; i++) if (!strcmp(s_wk[k].key, n[i])) return 1;
    return 0;
}
static DWORD s_wk_ms[WK_N];
static int s_cur_wk = -1, s_oth_wk = -1;     /* the kind in its hands, and the other one it carries (-1: none / not known) */
static DWORD s_last_kill_t;
typedef struct { int k; V3 at; DWORD t, went, trip; } WSeen;   /* t: last seen; went: last there or given up; trip: set off */
static WSeen s_wseen[12];                    /* weapons it has seen lying about this match */
static int s_wseen_n;
static int wkind(uint32_t tag)
{
    const char *n;
    int i;
    if (tag == NONE_IDX || !tag) return -1;
    n = tag_name(tag);
    for (i = 0; i < WK_N; i++) if (strstr(n, s_wk[i].key)) return i;
    return -1;
}
/* alone in the campaign: the plasma pistol's little bolts are worth next to nothing, and a needler's burst kills a Brute */
static float solo_pow(int k, uint32_t foe)
{
    if (!strcmp(s_wk[k].key, "plasma_pistol")) return -0.5f;
    if (!strcmp(s_wk[k].key, "needler") && enemy_kind(foe) == EK_BRUTE) return 0.38f;
    return s_wk[k].power;
}
static uint32_t s_rush_unit; static DWORD s_rush_t, s_rush_on, s_camo_last, s_fetch_on; static int s_ndl;      /* cloaked and at one of them with a punch */
static const char *wk_name(int k) { return k >= 0 ? s_wk[k].name : "weapon"; }
/* 2026-12-29: what each kind of gun did for this PC's bots on every map (data\\bot_memory\\_guns.txt: kills, deaths; x0.98 a
 * match). The strength given by hand sent them after battle rifles they died with (25 kills, 80 deaths) and past plasma
 * rifles they won with (406 to 227): in multiplayer the strength is only the first guess, the record decides. */
static float s_gun_k[WK_N], s_gun_d[WK_N];
static float gun_worth(int k)
{
    float g = s_gun_d[k] > 20.0f ? 20.0f / s_gun_d[k] : 1.0f, m = s_wrec_d[k] > 15.0f ? 7.5f / s_wrec_d[k] : 0.5f;
    float v = (s_wk_kills[k] + m * s_wrec_k[k] + g * s_gun_k[k] + 4.0f * (0.7f + 1.5f * s_wk[k].power)) /
              (s_wk_deaths[k] + m * s_wrec_d[k] + g * s_gun_d[k] + 4.0f);
    return v > 3.0f ? 3.0f : v;
}
static float wk_pull(int k, int as_new)
{
    float rec;
    if (k < 0) return 0.0f;
#ifndef H2_BOT_REMOTE
    if (s_mp) return 0.45f * gun_worth(k) + (as_new && s_gun_k[k] + s_gun_d[k] < 10.0f && !s_wk_ms[k] ? 0.15f : 0.0f);
#endif
#ifdef H2_BOT_REMOTE
    /* strong weapons by their worth, no trying out of weak ones while losing (plasma pistol, needler, magnum) */
    if (as_new && s_wk[k].power < 0.30f) return 0.0f;
    return s_wk[k].power * 1.5f + 0.1f;
#endif
    /* its own record with it: this match, and half the weight of the matches before on this map (wrec) */
    rec = (s_wk_kills[k] + 0.5f * s_wrec_k[k] + 1.0f) / (s_wk_deaths[k] + 0.5f * s_wrec_d[k] + 1.0f);
    if (rec > 3.0f) rec = 3.0f;
    return s_wk[k].power + 0.25f * rec + (as_new && !s_wk_ms[k] && s_wrec_k[k] + s_wrec_d[k] < 3.0f ? 0.30f : 0.0f);
}
static void wk_reset(DWORD now)
{
    memset(s_wk_kills, 0, sizeof s_wk_kills); memset(s_wk_deaths, 0, sizeof s_wk_deaths); memset(s_wk_ms, 0, sizeof s_wk_ms);
    s_wseen_n = 0; s_last_kill_t = now; s_veh_kills = s_veh_deaths = 0; s_noway_n = 0;
}

#define DM_P 16
typedef struct {
    uint32_t unit, wpn;
    V3 known, pos, vel;       /* known: where last seen / tracked / heard; pos, vel: samples (the tracker needs speed) */
    DWORD known_t, seen_t, pos_t, fired_t, style_t, went_t, ray_t, guess_t, near_t, floor_t;
    float seen_z, off_b, off_d;   /* the last height seen; how far off its idea of an unseen one is (bearing, distance) */
    int src, rounds;          /* src: 1 seen, 2 tracker, 3 heard */
    float speed;
    float approach, still;    /* its style, from sightings: speed toward me (averaged), part of sightings standing still */
    int obs, style;           /* sightings sampled; style 0 not known yet, 1 rusher, 2 camper, 3 balanced */
} DmKnow;
static DmKnow s_dk[DM_P];
enum { DM_TIGHT, DM_LEADER, DM_HUNT, DM_PICK };
static const char *s_dm_names[] = { "tight game: make the fight",
                                    "I lead: avoid the fight unless I have the advantage, hide with my back to a wall, move when hunted",
                                    "someone leads: hunting the leader (where it was last seen or heard)",
                                    "someone leads: picking off the others while they go after the leader" };
static const char *s_dm_styles[] = { "?", "rusher", "camper", "balanced" };
static int s_dm_strat = DM_TIGHT, s_my_slot = -1, s_lead_slot = -1, s_lead_by, s_score_sum;
static int s_score[DM_P];
static int s_kills[DM_P], s_kill_sum;
/* the match's table of statistics, the same in every game type: the multiplayer state [0x4F63B8] + 0x304, then
 * from +4 a row of 0x1C for each player: shorts round score, total score, kills, deaths, suicides, betrayals, assists.
 * 2026-12-28: kills were read off the score, so in CTF, assault and the like no kill ever counted, only deaths
 * (a test server: 89 kills and 455,000 deaths learned). -1: no table */
static int dm_kills(int slot)
{
    uint32_t st = MEM32(0x4F63B8);
    int k;
    if (st < 0x80000000u || st >= 0x84000000u) return -1;
    k = (int16_t)MEM16(st + 0x308 + slot * 0x1C + 4);
    return k < 0 || k > 9999 ? -1 : k;
}
/* 1: the game's own count of its deaths went up since the last one learned. 2026-12-29: before its slot was known (each match's
 * start is a jump too) every start counted as a death with the starting gun: 760 of 3,452 in a day of matches */
static int dm_died_once(void)
{
    static int was;
    uint32_t st = MEM32(0x4F63B8);
    int d;
    if (s_my_slot < 0 || s_my_slot >= DM_P || st < 0x80000000u || st >= 0x84000000u) return 0;
    d = (int16_t)MEM16(st + 0x308 + s_my_slot * 0x1C + 6);
    if (d == was) return 0;
    if (d < was) { was = d; return d > 0; }
    was = d;
    return 1;
}
static int s_hide = -1, s_hot = -1, s_hot_done[8], s_hot_i;
static DWORD s_hide_t, s_hunted_t, s_hot_t;

static uint32_t dm_datum(int slot)
{
    uint32_t size, hw, data;
    if (slot < 0 || !pool(0x4F54F4, &size, &hw, &data) || (uint32_t)slot >= hw) return 0;
    return data + slot * size;
}
static const char *dm_name(int slot)
{
    static char b[4][20];
    static int r;
    char *o;
    uint32_t e = dm_datum(slot);
    int i;
    r = (r + 1) & 3; o = b[r];
    if (!e) return "?";
    for (i = 0; i < 16; i++) { uint16_t c = MEM16(e + 0x44 + i * 2); if (!c) break; o[i] = c < 128 && c >= 32 ? (char)c : '?'; }
    o[i] = 0;
    return o[0] ? o : "?";
}

/* ---- the challenge for humans (2026-12-09, the user: "I want the bots to become more and more of a challenge to
 * human players"). Players are told apart by name: a bot's name is in data\bot_memory\_bots.txt (each bot adds its
 * own; the other machines' bots come with their map memory as "bot" lines) or data\bot_names.txt; any other name is a
 * human. Kills and deaths are put to a player from the scoreboard: the slot whose score went up as the bot died killed
 * it; its own score going up with a player in its sights is a kill of that player. Kept between matches: its weapon
 * record per map (wrec), where power weapons lie and how long they take to come back (wspot), where humans are seen
 * and where they killed bots from (spots "human", "human_kill"), each human's record against the bots
 * (_rivals.txt) and one skill level for all the bots on this PC (_challenge.txt): it goes up while humans out-score
 * the bots and down slowly while the bots win. The skill sets reaction time, turn speed, strafing, grenades and
 * head-height aim with precision weapons, never past what a good player does: no aim through walls, no knowing what
 * it can't see, reaction never under 150 ms. ---- */
#define BOTSET_MAX 64
static char s_botset[BOTSET_MAX][17];
static int s_botset_n;
#define WSP_MAX 24
typedef struct { int k, count; V3 at; float resp; DWORD taken_t, seen_t; } WSpot;   /* resp: seconds to come back */
static WSpot s_wsp[WSP_MAX];
static int s_wsp_n;
static DWORD s_up_t[DM_P][2];        /* when each slot's score last went up (the last two) */
static int s_vh_open, s_vh_kills, s_vh_deaths, s_vb_kills, s_vb_deaths, s_vh_top, s_vh_mine, s_vh_named;
static int s_lvl_said;      /* this match's "[BOT] level:" line is written (it waits for the bot's own slot and name) */
#define VH_MAX 12
static struct { char name[17]; int k, d; } s_vh[VH_MAX];   /* each human this match: my kills on them, their kills on me */
static int s_vh_n;
static int s_tgt_slot = -1;
static DWORD s_tgt_slot_t, s_match_t, s_react_until;
static float s_skill = 0.5f;

/* ---- bot difficulty (2026-12-28, the user: bots too easy, "I literally went 20 and 0"; levels like Halo 3's, and
 * "the ability to pick multiple difficulty levels"): [server] bot_difficulty in a server's server.ini sets the skill
 * above: auto (the learned level from _challenge.txt, as before), easy 0.2, normal 0.5, heroic 0.75, legendary 1.0
 * (the hardest fair level), mythic 1.35 (past the fair caps: reaction down to 70 ms, faster turns, side-steps and
 * grenades), mixed (easy to mythic), or a list (heroic,legendary,mythic): each bot draws one of the listed levels
 * at every match start, and again at once when the setting changes during a match. A fixed level leaves the learned
 * one in _challenge.txt as it was. The game's own bots take it from the Bot difficulty setting (its menu, F1), and a
 * server's console and web page change it too. H2_BOT_DIFFICULTY_FILE shares it between the programs on one PC
 * (h2_bot_difficulty_follow below). ---- */
enum { H2_BOTDIFF_AUTO, H2_BOTDIFF_EASY, H2_BOTDIFF_NORMAL, H2_BOTDIFF_HEROIC, H2_BOTDIFF_LEGENDARY, H2_BOTDIFF_MYTHIC };
#define H2_BOTDIFF_MIXED 0x3E   /* the levels as bits (1 << level): easy to mythic; 0 = auto */
#if BOT_PAD == 0
volatile int g_h2_bot_difficulty;   /* the levels' bits */
static const char *const s_diff_names[] = { "auto", "easy", "normal", "heroic", "legendary", "mythic" };
/* "heroic", "mixed", "heroic,legendary,mythic" (commas, spaces, + or |): the levels' bits; anything else: auto */
int h2_bot_difficulty_parse(const char *v)
{
    int mask = 0, i;
    char w[24];
    while (v && *v) {
        size_t n = strcspn(v, ", +|\t\r\n");
        if (n && n < sizeof w) {
            memcpy(w, v, n); w[n] = 0;
            if (!_stricmp(w, "mixed")) mask |= H2_BOTDIFF_MIXED;
            else for (i = H2_BOTDIFF_EASY; i <= H2_BOTDIFF_MYTHIC; i++) if (!_stricmp(w, s_diff_names[i])) mask |= 1 << i;
        }
        v += n;
        if (*v) v++;
    }
    return mask;
}
const char *h2_bot_difficulty_name(int d)
{
    return d >= 0 && d < (int)(sizeof s_diff_names / sizeof s_diff_names[0]) ? s_diff_names[d] : "auto";
}
/* the levels' bits in bot_difficulty's words: "auto", one level, "mixed" (all five) or a list ("heroic,legendary") */
void h2_bot_difficulty_text(int mask, char *out, size_t n)
{
    int i;
    size_t at = 0;
    if (!n) return;
    out[0] = 0;
    mask &= H2_BOTDIFF_MIXED;
    if (!mask) { snprintf(out, n, "auto"); return; }
    if (mask == H2_BOTDIFF_MIXED) { snprintf(out, n, "mixed"); return; }
    for (i = H2_BOTDIFF_EASY; i <= H2_BOTDIFF_MYTHIC; i++)
        if ((mask & (1 << i)) && at < n) {
            int w = snprintf(out + at, n - at, "%s%s", at ? "," : "", s_diff_names[i]);
            if (w < 0) break;
            at += (size_t)w;
        }
}
/* the menus' Bot difficulty choice (0 auto, 1 easy .. 5 mythic, 6 mixed) as the levels' bits, and back: a list of
 * some levels (a server.ini's) has Mixed's place */
int h2_bot_difficulty_of_choice(int v) { return v <= 0 ? 0 : v >= 6 ? H2_BOTDIFF_MIXED : 1 << v; }
int h2_bot_difficulty_choice(int mask)
{
    int v;
    for (v = 0; v < 6; v++) if (h2_bot_difficulty_of_choice(v) == (mask & H2_BOTDIFF_MIXED)) return v;
    return 6;
}
/* The bot difficulty shared by the programs on one PC: H2_BOT_DIFFICULTY_FILE names a text file holding it in
 * bot_difficulty's words, one line ("mixed"). The launcher scripts give it to the game and to the servers they start,
 * so the game's menu, a server's console or web page and the launcher's own command all set every bot's level. Each
 * program reads the file again at most once a second while its bots play (dm_scores) or its menu shows, and writes it
 * when the difficulty is changed there. Without it each program keeps its own setting. */
const char *h2_bot_difficulty_file(void)
{
    static char path[MAX_PATH];
    static int done;
    if (!done) {
        const char *e = getenv("H2_BOT_DIFFICULTY_FILE");
        snprintf(path, sizeof path, "%s", e ? e : "");
        done = 1;
    }
    return path[0] ? path : NULL;
}
/* reads the file (now: at once, else at most once a second); 1 when it changed g_h2_bot_difficulty. A line that is
 * not a difficulty (an empty or half-written file) changes nothing. */
int h2_bot_difficulty_follow(int now)
{
    static DWORD at;
    const char *path = h2_bot_difficulty_file();
    char line[128];
    FILE *f;
    int mask = -1;
    DWORD t = GetTickCount();
    if (!path || (!now && at && t - at < 1000)) return 0;
    at = t | 1;
    if ((f = fopen(path, "r")) == NULL) return 0;
    while (fgets(line, sizeof line, f)) {
        char *v = line, *e;
        while (*v == ' ' || *v == '\t') v++;
        if (*v == '#' || *v == ';' || *v == '\r' || *v == '\n' || !*v) continue;
        for (e = v + strlen(v); e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t'); e--) e[-1] = 0;
        mask = h2_bot_difficulty_parse(v);
        if (!mask && _stricmp(v, "auto")) mask = -1;
        break;
    }
    fclose(f);
    if (mask < 0 || mask == g_h2_bot_difficulty) return 0;
    g_h2_bot_difficulty = mask;
    return 1;
}
/* a new difficulty from this program (the game's menu, a server's console or web page): the file first (written
 * whole, then put in place, so a reader never sees half of it), then the setting */
void h2_bot_difficulty_set(int mask)
{
    const char *path = h2_bot_difficulty_file();
    mask &= H2_BOTDIFF_MIXED;
    if (path) {
        char tmp[MAX_PATH + 32], words[64];
        FILE *f;
        h2_bot_difficulty_text(mask, words, sizeof words);
        snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
        if ((f = fopen(tmp, "w")) != NULL) {
            int ok = fprintf(f, "%s\n", words) > 0;
            if (fclose(f) != 0) ok = 0;
            if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
        }
    }
    g_h2_bot_difficulty = mask;
}
#else
extern volatile int g_h2_bot_difficulty;
const char *h2_bot_difficulty_name(int d);
int h2_bot_difficulty_follow(int now);
#endif
static int s_diff = H2_BOTDIFF_AUTO;  /* this bot's level this match (one drawn from the list) */
static int s_diff_from;               /* the setting it was drawn from (a change during the match: drawn again) */
static float s_skill_auto = 0.5f;     /* the learned skill (_challenge.txt): never a fixed level's */
/* A match with a fixed level in it, even for a part, teaches nothing about fighting: its results come from another
 * skill than the learned one (2026-12-29, the user: a fixed level must not touch what the bots learned). The skill,
 * the weapon records, melee distances, vehicles' damage, pairing and objective tactics stay as they were; maps,
 * routes, spots and where weapons lie are learned on. */
static int s_fix_match;
static int fight_learns(void) { return !s_mp || (!s_fix_match && !g_h2_bot_difficulty); }
/* at each match start: a level drawn from the setting's list replaces the learned skill skill_load read. The draw has
 * a generator of its own, seeded from this program's id, the clock and the bot's pad: rand() was never seeded, so
 * every bot drew the same level every match (2026-12-28, a server's mixed: player 1 legendary, 2 heroic, 3 normal,
 * 4 easy, never mythic). The seed goes through murmur3's finalizer: the bots of one server (one program, a copy of
 * this file each, h2_bot_p2.c ..) draw at the same moment, and seeds that close made xorshift's first numbers alike
 * (three bots of one server all normal). */
static uint32_t skill_mix(uint32_t h)
{
    h ^= h >> 16; h *= 0x85EBCA6Bu;
    h ^= h >> 13; h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h;
}
static unsigned skill_rand(void)
{
    static uint32_t x;
    if (!x) {
        x = skill_mix(skill_mix((uint32_t)GetTickCount() ^ ((uint32_t)GetCurrentProcessId() * 2654435761u)) ^
                      ((uint32_t)(BOT_PAD + 1) * 0x27D4EB2Fu) ^ (uint32_t)(uintptr_t)&x);
        if (!x) x = 0x9E3779B9u;
    }
    x ^= x << 13;          /* xorshift32 */
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

static void skill_pick(void)
{
    static const float lv[] = { 0.2f, 0.5f, 0.75f, 1.0f, 1.35f };   /* easy, normal, heroic, legendary, mythic */
    int mask = g_h2_bot_difficulty, n = 0, i, k;
    s_diff_from = mask;
    for (i = H2_BOTDIFF_EASY; i <= H2_BOTDIFF_MYTHIC; i++) if (mask & (1 << i)) n++;
    s_diff = H2_BOTDIFF_AUTO;
    s_skill = s_skill_auto;
    if (n) {
        s_fix_match = 1;
        k = (int)(skill_rand() % (unsigned)n);
        for (i = H2_BOTDIFF_EASY; i <= H2_BOTDIFF_MYTHIC; i++) if ((mask & (1 << i)) && k-- == 0) { s_diff = i; break; }
        s_skill = lv[s_diff - H2_BOTDIFF_EASY];
    }
}

/* past 1.0 (mythic) the reaction floor drops from 150 to 70 ms and turns, side-steps and grenades go on getting
 * faster up to a cap (a faster turn than that overshoots); head aim (sk_head) stays at legendary's */
static float sk_react(void)
{
    float r = 350.0f - 400.0f * s_skill, lo = s_skill > 1.0f ? 70.0f : 150.0f;
    return r < lo ? lo : r > 350.0f ? 350.0f : r;
}
static float sk_lv(float cap) { return s_skill < cap ? s_skill : cap; }
static float sk_turn(void) { return DMK ? 1.3f - 0.6f * sk_lv(1.25f) : 1.0f; }      /* x the turn setting: smaller turns faster */
static float sk_strafe(void) { return DMK ? 1.4f - 0.8f * sk_lv(1.2f) : 1.0f; }     /* x the strafe interval */
static float sk_grenade(void) { return DMK ? 1.4f - 0.8f * sk_lv(1.2f) : 1.0f; }    /* x the grenade interval */
/* where a unit's head is: the node its animation graph calls "head" (the string id is the same in every map), out of the
 * object's node matrices (+0x114: u16 size, u16 offset; 52 bytes each, the position last) */
static int s_head_aim;      /* solo: this step's aim is at a head */
static uint32_t bot_tag(uint32_t index)
{
    uint32_t tt = MEM32(0x4F0414), e;
    if (index == NONE_IDX || tt < 0x10000u) return 0;
    e = tt + (index & 0xFFFFu) * 16u;
    return MEM32(e + 4) == index ? MEM32(e + 8) : 0;
}
/* solo: how near it goes to one it can see, by the gun in hand (a rifle from afar, a shotgun close up) */
static int s_strong;         /* solo: Elites, Brutes and the like within 9 */
static int s_drones;         /* solo: Drones about */
#define SPRAYS(k) ((k) >= 0 && (!strcmp(s_wk[k].key, "smg") || strstr(s_wk[k].key, "plasma_rifle")))
static V3 s_quiet;           /* solo: where it was just before this fight began (a doorway, a corridor) */
static int s_quiet_ok;
/* solo: after dying to a crowd here it stops rushing in (Outskirts' last fort, 2026-12-25: 7 deaths in 4 minutes, each one
 * straight into 6 of them on an open beach): from then on it stops this far off, shoots from there, goes for cover early
 * and lets them come. Each death nearby adds to it; when nothing falls for a while it comes nearer after all */
static struct { V3 at; int n; DWORD t; } s_lesson[8];
static float s_stand;        /* how far off it stops now; 0: no lesson here, or few of them */
static char s_lesson_map[64];
static DWORD s_arm_t;        /* the last death or load */
/* kept from run to run: bot_memory\_lessons.txt, "<map> <x> <y> <z> <deaths>"; the other maps' lines stay as they are */
static void lesson_file(int save)
{
    static char keep[16384];
    char path[MAX_PATH], line[200], nm[64];
    FILE *f;
    int i, k = 0, n;
    V3 a;
    bot_path(path, sizeof path, "bot_memory\\_lessons.txt");
    keep[0] = 0;
    if ((f = fopen(path, "r")) != NULL) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "%63s %f %f %f %d", nm, &a.x, &a.y, &a.z, &n) != 5) continue;
            if (strcmp(nm, s_mem_map)) { if (strlen(keep) + strlen(line) + 1 < sizeof keep) strcat(keep, line); }
            else if (!save && k < 8) { s_lesson[k].at = a; s_lesson[k].n = n; s_lesson[k++].t = GetTickCount(); }
        }
        fclose(f);
    }
    if (!save || (f = fopen(path, "w")) == NULL) return;
    fputs(keep, f);
    for (i = 0; i < 8; i++) if (s_lesson[i].n) fprintf(f, "%s %.1f %.1f %.1f %d\n", s_mem_map, s_lesson[i].at.x, s_lesson[i].at.y, s_lesson[i].at.z, s_lesson[i].n);
    fclose(f);
}
static DWORD s_bunk_t;      /* h2_story.inc: in the bunker, on the way to its panel */
static int solo_lessons(V3 me)
{
    int i, n = 0;
    if (s_mem_map[0] && strcmp(s_lesson_map, s_mem_map)) { memset(s_lesson, 0, sizeof s_lesson); snprintf(s_lesson_map, sizeof s_lesson_map, "%s", s_mem_map); lesson_file(0); }
    for (i = 0; i < 8; i++) if (s_lesson[i].n && dist3d(s_lesson[i].at, me) < 30.0f && fabsf(s_lesson[i].at.z - me.z) < 7.0f && s_lesson[i].n > n) n = s_lesson[i].n;
    return n;
}
static DWORD s_life_t, s_life_ms; static int s_dash; static int s_ckp_rounds; static DWORD s_lip_until, s_hole_t /* down through a hole on purpose */; static int s_lip_n; static DWORD s_ck_seen_t;      /* when the game last made a checkpoint (h2_ckpt.inc) */
static DWORD s_tunnel_t;      /* got out of a vehicle because the way is too narrow */
static int s_push_end;        /* the last 35 of a run: nothing but running and shooting */
static DWORD s_aboard_t;      /* on the Scarab */
static DWORD s_deck_t;       /* on the platform over the Scarab's deck: rockets at the crew, no fixed gun */
static V3 s_kit_at; static DWORD s_kit_t;         /* on its way to the weapon this stage needs (h2_story.inc, story_siege) */
static DWORD s_push_t; static V3 s_push_at;     /* running for the next save place (h2_story.inc) */
static void solo_lesson(V3 at, DWORD now)
{
    if (!s_dash) s_life_ms = s_life_t ? now - s_life_t : 0;      /* how long keeping off lasted the last time */
    s_life_t = now;
    int i, o = 0;
    memset(s_vfail, 0, sizeof s_vfail); memset(s_pick_ban_t, 0, sizeof s_pick_ban_t); memset(s_pick_ban, 0xFF, sizeof s_pick_ban);      /* everything is back where it was: so are the vehicles it gave up on */
    solo_lessons(at);
    for (i = 0; i < 8; i++) {
        if (s_lesson[i].n && dist3d(s_lesson[i].at, at) < 25.0f && fabsf(s_lesson[i].at.z - at.z) < 7.0f) { o = i; break; }
        if (!s_lesson[i].n || s_lesson[i].t < s_lesson[o].t) o = i;
    }
    if (i == 8) s_lesson[o].n = 0;
    s_lesson[o].at = at; s_lesson[o].t = now;
    s_lesson[o].n++;
    lesson_file(1); s_arm_t = now;
    bot_log("[BOT] lesson: died %d times round %.1f %.1f: keeping farther off when there are many of them\n", s_lesson[o].n, at.x, at.y);
}
/* on a dropship's gun: rifle rounds don't bring it down, and shooting back means standing in its fire */
static uint32_t root_vehicle(uint32_t idx);
static int on_dropship(uint32_t obj)
{
    uint32_t v = MEM32(obj + 0x14), o;
    if (v == NONE_IDX || (v = root_vehicle(v)) == NONE_IDX || !(o = object_ptr(v))) return 0;
    return strstr(tag_name(MEM32(o)), "phantom") != NULL || strstr(tag_name(MEM32(o)), "dropship") != NULL;
}
#define SNIPES(k) ((k) >= 0 && (!strcmp(s_wk[k].key, "beam_rifle") || !strcmp(s_wk[k].key, "sniper_rifle")))      /* poor at arm's length */
#define BLASTS(k) ((k) >= 0 && (!strcmp(s_wk[k].key, "rocket_launcher") || !strcmp(s_wk[k].key, "flak_cannon")))     /* its own shot kills it up close */
static int s_lesson_n;       /* solo: deaths round here */
static DWORD s_wedge_t;
static V3 s_wedge_at;        /* solo: where a vehicle got wedged for good: on foot from there (Metropolis' tunnel end, 2026-12-25: back into the tank again and again) */
static float s_shell_up = 0.06f;      /* a Wraith's shell: how far above the look it leaves, from the last ones */
static DWORD s_coax_t;       /* the tank's machine gun held until then */
static DWORD s_through_t;    /* driving past them, last */
static DWORD s_fly_up, s_fly_up0;
static int s_fly_on;         /* campaign: flying a Banshee to its goal (1), waiting for a way (2) */
static DWORD s_run_ride_t;   /* a marked road through a crowd is being driven: boost between its points too */
static V3 s_ride_wp;      /* the point of its way it drives at now */
static DWORD s_boost_t;      /* a Ghost's boost (left trigger) held until then */
static int s_dash;           /* solo: run for the next place through them, shooting on the way */
static int kind_near(const Enemy *en, int n_en, int kind, float r)
{
    int i;
    for (i = 0; i < n_en; i++) if (en[i].d < r && enemy_kind(en[i].obj) == kind) return 1;
    return 0;
}
/* among the Flood, a sword or a shotgun one of them dropped within reach: worth taking with the others right there, on a
 * run too (2026-12-26 Quarantine Zone: he never looked at the ground with an enemy within 5, which was always) */
static DWORD s_grab_t;
static int kind_has(uint32_t mine, const char *kind)      /* one of these on it, with rounds */
{
    int k;
    for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4), p; if (o != NONE_IDX && (p = object_ptr(o)) && strstr(tag_name(MEM32(p)), kind) && weapon_rounds(p) + (int16_t)MEM16(p + 0x22C) > 0) return 1; }
    return 0;
}
static int hangar_done(V3 me, DWORD now);
static DWORD s_rods_t;      /* a rod gun with rods in it on him */
static DWORD s_rod_want; static V3 s_rod_at;      /* one lies near and he goes for it */
static int rod_dash(DWORD now) { return s_rod_want && s_life_t && !(s_life_t > s_rod_want) && now - s_life_t < 9000 && now - s_rods_t > 300; }
static int bridge_rods(V3 me) { return !(s_maus_in && GetTickCount() - s_maus_in < 600000) && strstr(s_mem_map, "07a_highcharity") && me.x > 378.0f && me.x < 402.0f && fabsf(me.y + 172.0f) < 5.0f; }      /* the Mausoleum's bridge: seven of them stand within 3 of each other at its end, and one lies before them */
/* a gun is about to be changed for a better one: the empty one goes, not the loaded one in hand */
static DWORD s_loot_t; static V3 s_loot_at;      /* the Mausoleum, empty hands: this gun lies there with rounds in it */
static DWORD s_arm_t; static int s_fin;      /* the hall is won: three Elites come through its door, and it is over when he is through it */
#define LOOTING ((s_all_dry || now - s_arm_t < 7600) && s_pick_idx != NONE_IDX && now - s_loot_t < 7600)
static int hall_gun(uint32_t o) { const char *n = tag_name(MEM32(o)); return (strstr(n, "flak_cannon") || strstr(n, "needler")) && weapon_rounds(o) > 0; }
static int empty_out(uint32_t mine, DWORD now)      /* 1: wait with the pickup, the good one is still in hand */
{
    uint32_t wi, w = current_weapon(mine, &wi), o; int k;
    if (!w || weapon_rounds(w) <= 0) return 0;
    for (k = 0; k < 4; k++) if ((o = MEM32(mine + 0x218 + k * 4)) != NONE_IDX && o != wi && (o = object_ptr(o)) && (weapon_rounds(o) <= 0 || (hall_gun(w) && !hall_gun(o)))) {
        if (now - s_switch_t > 1200) { s_switch_t = now; bot_log("[BOT] weapons: the lesser one out, to change that\n"); }
        s_solo_swap = now + 4000; return 1;
    }
    return 0;
}
static uint32_t flood_grab(uint32_t mine, V3 me, const Enemy *en, int n_en, DWORD now)
{
    uint32_t size, hw, data, i, best = NONE_IDX;
    float bd = 6.0f;
    int k, has_shot = 0;
    int maus = s_maus_in && now - s_maus_in < 1500 && s_maus_left <= 4, rod = s_maus_t0 && now - s_maus_t0 > 50000 && now - s_maus_in < 120000 && !(kind_has(mine, "flak_cannon") && kind_has(mine, "needler")) && strstr(s_mem_map, "07a_");
    const char *rk = kind_has(mine, "flak_cannon") ? "needler" : "flak_cannon";
    { uint32_t o; for (k = 0; k < 4; k++) if ((o = MEM32(mine + 0x218 + k * 4)) != NONE_IDX && (o = object_ptr(o)) && strstr(tag_name(MEM32(o)), "flak_cannon") && weapon_rounds(o) + (int16_t)MEM16(o + 0x22C) > 0) s_rods_t = now; }
    if (now - s_rods_t > 300 && s_weapon_type >= 0 && (bridge_rods(me) || (now - s_life_t < 45000 && hangar_done(me, now))) && pool(0x4ECBD0, &size, &hw, &data)) {      /* The Arbiter's hangar: three rod guns lie there, and fourteen of them stand close together */
        float rd = 9.0f;
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, obj, idx; V3 at; float d;
            if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(obj = MEM32(e + 8)) || MEM32(obj + 0x14) != NONE_IDX || !strstr(tag_name(MEM32(obj)), "flak_cannon") || weapon_rounds(obj) + (int16_t)MEM16(obj + 0x22C) < 2) continue;
            at = v3_at(obj + 0x64); idx = ((uint32_t)MEM16(e) << 16) | i; d = dist3d(at, me);
            if (d >= rd || pick_banned(idx, now) || (ng_on() && ng_near(at, 1.0f, 1.4f) < 0)) continue;
            rd = d; best = idx; s_rod_at = at;
        }
        if (best != NONE_IDX) {
            if (now - s_rod_want > 3000) bot_log("[BOT] fight: a fuel rod gun %.0f away first\n", rd);
            s_rod_want = now; if (rd < 5.0f && n_en == 0) empty_out(mine, now);
            if (s_cur_wk >= 0 && s_oth_wk >= 0 && !strcmp(s_wk[s_cur_wk].key, "beam_rifle") && now - s_switch_t > 1500) { s_switch_t = now; s_solo_swap = now + 4000; }      /* the other one goes for it */
            return best;
        }
    }
    if (s_solo && s_all_dry && s_weapon_type >= 0 && s_maus_in && now - s_maus_in < 1500 && pool(0x4ECBD0, &size, &hw, &data)) {      /* two minutes with empty hands on the gallery, five loaded guns on the floor (2026-12-29) */
        float bs = 60.0f; static uint32_t was;
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, obj, idx; V3 at; float sc; const char *n; int q, rn;
            if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(obj = MEM32(e + 8)) || MEM32(obj + 0x14) != NONE_IDX) continue;
            n = tag_name(MEM32(obj)); rn = weapon_rounds(obj) + (int16_t)MEM16(obj + 0x22C);
            if (!(rn >= 4 || (strstr(n, "plasma_rifle") && MEMF(obj + 0x184) < 0.7f))) continue;
            at = v3_at(obj + 0x64); idx = ((uint32_t)MEM16(e) << 16) | i;
            if (at.x < 398.0f || at.x > 442.0f || fabsf(at.y + 172.0f) > 17.0f || at.z < -11.0f || at.z > -4.0f || pick_banned(idx, now) || (ng_on() && ng_near(at, 1.2f, 1.5f) < 0)) continue;
            sc = dist3d(at, me) - (strstr(n, "flak_cannon") ? 8.0f : 0.0f) - (idx == was ? 4.0f : 0.0f);
            for (q = 0; q < n_en; q++) if (dist3d(en[q].at, at) < 4.5f) sc += 10.0f;
            if (sc < bs) { bs = sc; best = idx; s_loot_at = at; }
        }
        if (best != NONE_IDX) { if (now - s_loot_t > 3000 || best != was) bot_log("[BOT] fight: empty hands: to the %s at %.1f %.1f %.1f\n", tag_name(MEM32(object_ptr(best))), s_loot_at.x, s_loot_at.y, s_loot_at.z); was = best; s_loot_t = now; return best; }
    }
    if (s_solo && s_weapon_type >= 0 && s_maus_in && now - s_maus_in < 1500) {      /* the hall's last wave: a full carbine for the empty gun, no sword (five lives of sword and rod gun in turns, 2026-12-29) */
        static DWORD life; int c = 0; float bs = 18.0f;
        if (life != s_life_t) { life = s_life_t; s_fin = 0; }
        if (s_maus_left == 0 && now - s_life_t > 1200) { if (!s_fin) bot_log("[BOT] entrance: the hall is won: the last wave\n"); s_fin = 1; }
        for (k = 0; k < 4; k++) { uint32_t o; if ((o = MEM32(mine + 0x218 + k * 4)) != NONE_IDX && (o = object_ptr(o)) && strstr(tag_name(MEM32(o)), "carbine")) c += weapon_rounds(o) + (int16_t)MEM16(o + 0x22C); }
        if (s_fin && c < 25 && pool(0x4ECBD0, &size, &hw, &data)) {
            for (i = 0; i < hw; i++) {
                uint32_t e = data + i * size, obj; V3 at; float sc; int q;
                if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(obj = MEM32(e + 8)) || MEM32(obj + 0x14) != NONE_IDX || !strstr(tag_name(MEM32(obj)), "carbine") || weapon_rounds(obj) + (int16_t)MEM16(obj + 0x22C) < 18) continue;
                at = v3_at(obj + 0x64); if (at.x < 404.0f || at.x > 432.0f || fabsf(at.y + 172.0f) > 16.0f || pick_banned(((uint32_t)MEM16(e) << 16) | i, now)) continue;
                sc = dist3d(at, me); for (q = 0; q < n_en; q++) if (dist3d(en[q].at, at) < 5.0f) sc += 9.0f;
                if (sc < bs) { bs = sc; best = ((uint32_t)MEM16(e) << 16) | i; s_loot_at = at; }
            }
            if (best != NONE_IDX) { if (now - s_arm_t > 3000) bot_log("[BOT] fight: a carbine %.1f away for the last ones\n", bs); s_arm_t = s_loot_t = now; if (dist2d(s_loot_at, me) < 4.0f) empty_out(mine, now); return best; }
        }
        if (s_fin) return NONE_IDX;
    }
    if (maus && (!n_en || (s_loot_t && now - s_loot_t < 20000))) return NONE_IDX;      /* the gun he just took goes for no sword, or he changes them for ever */
    if (maus) bd = 9.0f;
    if (rod && s_weapon_type >= 0) for (k = 0; k < 2; k++, rk = "needler") {
        if (k && (!strcmp(rk, "flak_cannon") || kind_has(mine, "needler"))) break;
        if (pool(0x4ECBD0, &size, &hw, &data)) {      /* the fuel rod gun a Drone left on the bridge: the last Elites stand close together */
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, obj, idx; V3 at;
            if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(obj = MEM32(e + 8)) || MEM32(obj + 0x14) != NONE_IDX || !strstr(tag_name(MEM32(obj)), rk) || weapon_rounds(obj) + (int16_t)MEM16(obj + 0x22C) < (rk[0] == 'n' ? 40 : 3)) continue;
            at = v3_at(obj + 0x64); s_rod_want = now; s_rod_at = at; if (dist2d(at, me) < 5.0f && n_en == 0 && empty_out(mine, now)) return NONE_IDX; idx = ((uint32_t)MEM16(e) << 16) | i;
            if (dist2d(at, me) > 20.0f || at.x < 366.0f || at.x > (s_maus_left <= 2 ? 424.0f : 416.0f) || pick_banned(idx, now) || (ng_on() && ng_near(at, 1.0f, 1.2f) < 0)) continue;
            return idx;
        } }
    }
    if (s_weapon_type < 0 || (!maus && !kind_near(en, n_en, EK_FLOOD, 14.0f)) || sword_has(mine) || !pool(0x4ECBD0, &size, &hw, &data)) return NONE_IDX;
    for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4), p; if (o != NONE_IDX && (p = object_ptr(o)) && strstr(tag_name(MEM32(p)), "shotgun") && weapon_rounds(p) > 0) has_shot = 1; }
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj, idx;
        const char *n;
        V3 at;
        float d;
        int sw;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type) continue;
        obj = MEM32(e + 8);
        if (!obj || MEM32(obj + 0x14) != NONE_IDX) continue;
        n = tag_name(MEM32(obj)); sw = strstr(n, "energy_blade") != NULL;
        if (maus && !sw) continue;
        if (!sw && (has_shot || !strstr(n, "shotgun") || weapon_rounds(obj) < 4)) continue;
        if (sw && MEMF(obj + 0x184) >= 0.9f) continue;
        at = v3_at(obj + 0x64); d = dist2d(at, me) - (sw ? 1.5f : 0.0f);
        idx = ((uint32_t)MEM16(e) << 16) | i;
        if (d >= bd || fabsf(at.z - me.z) > 1.5f || pick_banned(idx, now) || (ng_on() && ng_near(at, 1.0f, 1.2f) < 0)) continue;
        bd = d; best = idx;
    }
    return best;
}

/* Regret's sunken chamber: two Hunters come in once it is past the middle. First a rifle from the snipers, then on: no running for
 * the exit before two and a half minutes are up */
static int s_arm_first; static DWORD s_camo_run;      /* the Arbiter's camouflage put on right after coming back, to get past them */
static int hangar_lane(DWORD now);

static DWORD s_hh_t;      /* holding the corridor in The Arbiter's hangar */
static void solo_stand(V3 me, const Enemy *en, int n_en, DWORD now)
{
    static DWORD t0; static int was_n;
    int i, near_n = 0, n = solo_lessons(me);
    for (i = 0; i < n_en; i++) if (en[i].d < 32.0f && !on_dropship(en[i].obj)) near_n++;
    if (near_n < was_n || !near_n) t0 = now;
    was_n = s_near_n = near_n;
    s_stand = 0; s_lesson_n = n;
    static DWORD hunter_t;
    if (kind_near(en, n_en, EK_HUNTER, 40.0f)) hunter_t = now;
    s_arm_first = strstr(s_mem_map, "05b_deltatowers") && g_h2_ng_bsp == 1 && me.x < 0.0f && me.x > -46.0f && now - s_life_t < 150000 && (me.x > -24.0f || (hunter_t && now - hunter_t < 30000));
    if (s_arm_first && !s_push_t) { s_dash = 0; return; }
    if (now - s_hh_t < 1500) { s_dash = 0; s_stand = 0; return; }
    if (s_push_t || now - s_kit_t < 500 || now - s_bunk_t < 5000) { s_dash = 1; return; }
    if (s_camo_run && now - s_camo_run < 5500) { s_dash = 1; return; }      /* unseen: as far as it lasts */
    {   /* keeping off didn't do it twice here: run through; that didn't either: keep off again, and so on */
        int d = n && ((n - 1) / 2) % 2 == 1 && !(s_cur_wk >= 0 && s_wk[s_cur_wk].power >= 0.35f && s_wk[s_cur_wk].band > 0);      /* with a heavy gun: from afar */
        static DWORD dash_t; static int heavy_was;
        if (d && s_life_ms > 45000) d = 0;      /* keeping off is getting somewhere: no running in among them */
        if (d && near_n >= 4 && !s_dash && now - s_life_t > 10000) d = 0;      /* not in the middle of a fight that goes well */
        int heavy = s_cur_wk >= 0 && s_wk[s_cur_wk].power >= 0.35f && s_wk[s_cur_wk].band > 0;
        if (d != s_dash && now - dash_t < 12000 && !(heavy && !heavy_was)) d = s_dash;      /* two places it died at, side by side: one plan at a time */
        heavy_was = heavy;
        if (s_through_t && now - s_through_t < 5000) d = 1;      /* got past them: no turning round for them */
        if (d != s_dash) dash_t = now;
        if (d != s_dash) bot_log("[BOT] lesson: %s here (%d deaths)\n", d ? "running through them" : "keeping my distance", n);
        s_dash = d;
    }
    if (n && !s_dash && near_n >= 3) {
        float s = 9.0f + 2.0f * (n > 4 ? 4 : n);
        if (now - t0 > 25000) s -= (now - t0 - 25000) / 2500.0f;
        s_stand = s > 5.0f ? s : 0;
    } else if (!n && near_n >= 5) {      /* a crowd, first time here: from its edge until it has thinned out (Metropolis' tunnel end: straight in among six) */
        float s = 11.0f - (now - t0 > 15000 ? (now - t0 - 15000) / 2500.0f : 0);
        s_stand = s > 5.0f ? s : 0;
    }
}
static float solo_range(float d, int kind)
{
    const char *k = s_cur_wk >= 0 ? s_wk[s_cur_wk].key : "";
    if (!strcmp(k, "shotgun") && kind != EK_HUNTER) return kind == EK_FLOOD ? s_stand > 0 ? 4.0f : 2.4f : kind == EK_ELITE ? 2.2f : 1.6f;      /* at 17 away it does nothing: let them come; out of the Flood's arms */
    if (s_stand > 0 && kind != EK_HUNTER && d > 3.0f) return s_stand;
    if (GetTickCount() < s_solo_in && kind != EK_HUNTER) return 1.5f;
    if (s_strong >= 2 && (kind == EK_ELITE || kind == EK_BRUTE) && s_cur_wk >= 0 && strcmp(k, "shotgun") && strcmp(k, "energy_blade")) return 8.0f;      /* two or more of them: one blow and a burst is the end of him (Cairo's docks, 2026-12-28) */
    if (d < 3.0f && kind != EK_HUNTER && s_strong < 2) return 1.05f;     /* this near: the melee, not a dance */
    if (kind == EK_SNIPER && !(s_cur_wk >= 0 && s_wk[s_cur_wk].band == 2)) return 2.5f;    /* no rifle: a duel from afar is theirs (Outskirts, 3 minutes of it) */
    if (!strcmp(k, "rocket_launcher") || !strcmp(k, "flak_cannon")) return 9.0f;
    if (!strcmp(k, "sniper_rifle") || !strcmp(k, "beam_rifle")) return 16.0f;
    if (!strcmp(k, "shotgun")) return 1.6f;
    if (!strcmp(k, "energy_blade")) return 1.0f;
    if (!strcmp(k, "smg") || strstr(k, "plasma_rifle")) return 4.5f;
    return s_cur_wk >= 0 && s_wk[s_cur_wk].band == 2 ? 11.0f : 7.0f;
}
static int head_of(uint32_t obj, V3 *out)
{
    uint32_t block = MEM32(obj + 0x114), n = (block & 0xFFFFu) / 52u, off = block >> 16, def, model, graph, list, j;
    if (!n || n > 160 || (block & 0xFFFFu) % 52u || off < 0x100u || off > 0x4000u) return 0;
    def = bot_tag(MEM32(obj)); model = def ? bot_tag(MEM32(def + 0x38)) : 0;
    graph = model ? bot_tag(MEM32(model + 0x14)) : 0; list = graph ? MEM32(graph + 0x10) : 0;
    if (!list || MEM32(graph + 0xC) != n) return 0;
    for (j = 0; j < n; j++)
        if (MEM32(list + j * 32u) == 0x04000095u) {
            V3 h = v3_at(obj + off + j * 52u + 40u), o = v3_at(obj + 0x30);
            if (!(dist3d(h, o) < 2.0f)) return 0;
            h.z += 0.05f; *out = h;
            return 1;
        }
    return 0;
}
/* a Hunter's bare skin, from its collision model (2026-12-26): the waist, a patch at the neck, one on the upper back; all else is
 * armour. Which one pays, before it and behind it, is learned: bot_memory\_hunter_parts.txt, seconds aimed there and body taken */
static float s_ha_s[2][3], s_ha_h[2][3];
/* what a weapon does to its flesh (the game's damage table: a sniper's round four times, bullets and carbine twice; needles next to nothing) */
static int hunter_rank(int wk)
{
    const char *k = s_wk[wk].key;
    if (strstr(k, "beam_rifle") || strstr(k, "sniper")) return 5;
    if (strstr(k, "shotgun") || strstr(k, "brute_shot") || strstr(k, "rocket") || strstr(k, "flak")) return 4;
    if (strstr(k, "carbine") || strstr(k, "battle") || strstr(k, "magnum")) return 3;
    if (strstr(k, "plasma_rifle") || strstr(k, "smg")) return 2;
    return 1;
}
static int hunter_part(uint32_t obj, int k, V3 *out)
{
    static const struct { int node; float x, y, z; } P[3] = { { 4, 0.07f, -0.02f, 0.0f }, { 10, -0.02f, 0.0f, -0.08f }, { 7, 0.28f, 0.05f, 0.0f } };
    uint32_t block = MEM32(obj + 0x114), off = block >> 16, m; float s; V3 f, l, u, o, c = v3_at(obj + 0x30);
    if ((block & 0xFFFFu) != 28u * 52u || off < 0x100u || off > 0x4000u) return 0;
    m = obj + off + (uint32_t)P[k].node * 52u; s = MEMF(m); f = v3_at(m + 4); l = v3_at(m + 16); u = v3_at(m + 28); o = v3_at(m + 40);
    out->x = o.x + s * (f.x * P[k].x + l.x * P[k].y + u.x * P[k].z);
    out->y = o.y + s * (f.y * P[k].x + l.y * P[k].y + u.y * P[k].z);
    out->z = o.z + s * (f.z * P[k].x + l.z * P[k].y + u.z * P[k].z);
    return dist3d(*out, c) < 2.5f;
}
static void hunter_aim(const Enemy *t, DWORD now, V3 *at)
{
    static const char *const nm[3] = { "waist", "neck", "upper back" };
    static int loaded, cur, cs = -1; static DWORD pick_t, last, said; static uint32_t who; static float body;
    char path[MAX_PATH]; FILE *f; int i, s = now - s_hb_t < 500 ? s_hb_beh < 0.0f : 0; float b = MEMF(t->obj + 0xEC); V3 h;
    bot_path(path, sizeof path, "bot_memory\\_hunter_parts.txt");
    if (!loaded) { loaded = 1; if ((f = fopen(path, "r")) != NULL) { for (i = 0; i < 6; i++) if (fscanf(f, "%f %f", &s_ha_s[i / 3][i % 3], &s_ha_h[i / 3][i % 3]) != 2) break; fclose(f); } }
    if (who != t->unit) { who = t->unit; body = b; cs = -1; }
    if (cs >= 0 && now - last < 200) {
        if (s_out_analog & 0x80) s_ha_s[cs][cur] += (now - last) * 0.001f;
        if (b < body - 0.004f && now - s_grenade_t > 4500) {
            s_ha_h[cs][cur] += body - b;
            bot_log("[BOT] hunter: a hit for %.2f, %s it at the %s with %s, %.1f away, %.2f left\n", body - b, cs ? "behind" : "before", nm[cur], s_cur_wk >= 0 ? s_wk[s_cur_wk].key : "-", t->d, b);
        }
    }
    body = b; last = now;
    if (cs != s || now - pick_t > 1500) {
        float best = -1.0f; cs = s; pick_t = now;
        for (i = 0; i < 3; i++) {      /* the waist first: by far the largest */
            float v = (s_ha_h[s][i] + (i == 0 ? 0.6f : 0.15f)) / (s_ha_s[s][i] + 4.0f);
            if (v > best) { best = v; cur = i; }
        }
        if (now - said > 15000) {
            said = now;
            bot_log("[BOT] hunter: parts (seconds/body taken), before then behind: waist %.1f/%.2f neck %.1f/%.2f back %.1f/%.2f, waist %.1f/%.2f neck %.1f/%.2f back %.1f/%.2f\n", s_ha_s[0][0], s_ha_h[0][0], s_ha_s[0][1], s_ha_h[0][1], s_ha_s[0][2], s_ha_h[0][2], s_ha_s[1][0], s_ha_h[1][0], s_ha_s[1][1], s_ha_h[1][1], s_ha_s[1][2], s_ha_h[1][2]);
            if ((f = fopen(path, "w")) != NULL) { for (i = 0; i < 6; i++) fprintf(f, "%.2f %.3f\n", s_ha_s[i / 3][i % 3], s_ha_h[i / 3][i % 3]); fclose(f); }
        }
    }
    if (hunter_part(t->obj, cur, &h)) { at->x += h.x - t->at.x; at->y += h.y - t->at.y; at->z += h.z - t->at.z; }
    else { static DWORD bad; if (now - bad > 15000) { bad = now; bot_log("[BOT] hunter: its parts could not be read (%08X)\n", MEM32(t->obj + 0x114)); } }
}
static float sk_head(void) { return DMK && s_skill > 0.55f ? 0.2f * (sk_lv(1.0f) - 0.55f) / 0.45f : 0.0f; }   /* up from the centre */

static int botset_has(const char *n)
{
    int i;
    for (i = 0; i < s_botset_n; i++) if (!strcmp(s_botset[i], n)) return 1;
    return 0;
}
static void botset_add(const char *n, int save)
{
    char path[MAX_PATH];
    FILE *f;
    if (!n[0] || !strcmp(n, "?") || botset_has(n) || s_botset_n >= BOTSET_MAX) return;
    snprintf(s_botset[s_botset_n++], 17, "%s", n);
    if (!save) return;
    mem_file(path, sizeof path, "_bots");
    mem_lock();
    if ((f = fopen(path, "a")) != NULL) { fprintf(f, "%s\n", n); fclose(f); }
    mem_unlock();
    bot_log("[BOT] challenge: %s is a bot (kept in _bots.txt)\n", n);
}
static void botset_read(const char *path)
{
    char line[128];
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *s = line, *e;
        while (*s == ' ' || *s == '\t') s++;
        for (e = s + strlen(s); e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'); e--) ;
        *e = 0;
        if (*s && *s != '#' && strlen(s) <= 16) botset_add(s, 0);
    }
    fclose(f);
}
static void botset_load(void)
{
    char path[MAX_PATH];
    int i;
    for (i = 0; i < BOT_BUILTIN_N; i++) botset_add(s_bot_builtin[i], 0);
    botset_add("Halo 2 Server", 0);
    mem_file(path, sizeof path, "_bots");
    mem_lock();
    botset_read(path);
    mem_unlock();
    bot_path(path, sizeof path, "bot_names.txt");
    botset_read(path);
}
/* a player slot that is a human (not this bot, not a name any bot has used) */
static int dm_human(int slot)
{
    const char *n;
    if (slot < 0 || slot >= DM_P || slot == s_my_slot || s_score[slot] < 0) return 0;
    n = dm_name(slot);
    return strcmp(n, "?") && !botset_has(n);
}
static int vh_index(int slot)
{
    const char *n = dm_name(slot);
    int i;
    for (i = 0; i < s_vh_n; i++) if (!strcmp(s_vh[i].name, n)) return i;
    if (s_vh_n == VH_MAX) return -1;
    snprintf(s_vh[s_vh_n].name, 17, "%s", n); s_vh[s_vh_n].k = s_vh[s_vh_n].d = 0;
    return s_vh_n++;
}

static int wk_by_key(const char *key)
{
    int i;
    for (i = 0; i < WK_N; i++) if (!strcmp(s_wk[i].key, key)) return i;
    return -1;
}
static void chal_map_reset(void)
{
    memset(s_wrec_k, 0, sizeof s_wrec_k); memset(s_wrec_d, 0, sizeof s_wrec_d);
    s_wsp_n = 0;
    s_tm_pk = s_tm_pd = s_tm_ak = s_tm_ad = 0;
    memset(s_obl_ok, 0, sizeof s_obl_ok); memset(s_obl_fail, 0, sizeof s_obl_fail);
}
static void chal_write(FILE *f)
{
    int i;
    for (i = 0; i < WK_N; i++) if (s_wrec_k[i] + s_wrec_d[i] > 0.05f) fprintf(f, "%s %s %.2f %.2f\n", wk_single(i) ? "wsingle" : "wkills", s_wk[i].key, s_wrec_k[i], s_wrec_d[i]);
    for (i = 0; i < s_wsp_n; i++) fprintf(f, "wspot %s %.2f %.2f %.2f %d %.0f\n", s_wk[s_wsp[i].k].key, s_wsp[i].at.x, s_wsp[i].at.y,
                                          s_wsp[i].at.z, s_wsp[i].count, s_wsp[i].resp);
    for (i = 0; i < s_botset_n; i++) fprintf(f, "bot %s\n", s_botset[i]);
    if (s_tm_pk + s_tm_pd + s_tm_ak + s_tm_ad > 0.05f) fprintf(f, "pairs %.2f %.2f %.2f %.2f\n", s_tm_pk, s_tm_pd, s_tm_ak, s_tm_ad);
    for (i = 0; i < OBL_N; i++) {
        int a, n = 0;
        for (a = 0; a < OBL_ARMS; a++) n += s_obl_ok[i][a] + s_obl_fail[i][a];
        if (n) fprintf(f, "obl %s %d %d %d %d %d %d\n", s_obl_def[i].key, s_obl_ok[i][0], s_obl_fail[i][0], s_obl_ok[i][1],
                       s_obl_fail[i][1], s_obl_ok[i][2], s_obl_fail[i][2]);
    }
}
static WSpot *wsp_find(int k, V3 at, int add)
{
    int i;
    for (i = 0; i < s_wsp_n; i++) if (s_wsp[i].k == k && dist3d(s_wsp[i].at, at) < 3.0f) return &s_wsp[i];
    if (!add || s_wsp_n == WSP_MAX || spot_bogus(at)) return NULL;
    memset(&s_wsp[s_wsp_n], 0, sizeof s_wsp[0]);
    s_wsp[s_wsp_n].k = k; s_wsp[s_wsp_n].at = at;
    return &s_wsp[s_wsp_n++];
}
/* a line of the map file (merge: another bot's file): 1 if it was one of these */
static int chal_line(const char *line, int merge)
{
    char key[32];
    float a, b, x, y, z, r;
    int k, c, n;
    if (sscanf(line, "wkills %31s %f %f", key, &a, &b) == 3 && wk_single(wk_by_key(key))) return 1;      /* the trigger held: before 2026-12-29 */
    if (sscanf(line, "wkills %31s %f %f", key, &a, &b) == 3 || sscanf(line, "wsingle %31s %f %f", key, &a, &b) == 3) {
        if ((k = wk_by_key(key)) >= 0 && (!merge || a + b > s_wrec_k[k] + s_wrec_d[k])) { s_wrec_k[k] = a; s_wrec_d[k] = b; }
        return 1;
    }
    if (sscanf(line, "wspot %31s %f %f %f %d %f", key, &x, &y, &z, &c, &r) == 6) {
        WSpot *w;
        if ((k = wk_by_key(key)) >= 0 && (w = wsp_find(k, v3(x, y, z), 1)) != NULL) {
            if (c > w->count) w->count = c;
            if (r > 0 && (w->resp <= 0 || !merge)) w->resp = r;
        }
        return 1;
    }
    {
        int o[6], j, tot = 0, have = 0;
        if (sscanf(line, "obl %31s %d %d %d %d %d %d", key, &o[0], &o[1], &o[2], &o[3], &o[4], &o[5]) == 7) {
            for (k = 0; k < OBL_N && strcmp(key, s_obl_def[k].key); k++) {}
            if (k < OBL_N) {
                for (j = 0; j < OBL_ARMS; j++) { tot += o[j * 2] + o[j * 2 + 1]; have += s_obl_ok[k][j] + s_obl_fail[k][j]; }
                if (!merge || tot > have)   /* another bot's file: the one with more tries */
                    for (j = 0; j < OBL_ARMS; j++) { s_obl_ok[k][j] = o[j * 2]; s_obl_fail[k][j] = o[j * 2 + 1]; }
            }
            return 1;
        }
    }
    if (!strncmp(line, "wrec ", 5) || !strncmp(line, "team ", 5)) return 1;      /* the records before 2026-12-28: deaths without the kills */
    if (sscanf(line, "pairs %f %f %f %f", &a, &b, &x, &y) == 4) {   /* team play: kills/deaths paired, alone */
        if (!merge || a + b + x + y > s_tm_pk + s_tm_pd + s_tm_ak + s_tm_ad) { s_tm_pk = a; s_tm_pd = b; s_tm_ak = x; s_tm_ad = y; }
        return 1;
    }
    if (!strncmp(line, "bot ", 4)) {
        char nm[32];
        n = 0;
        snprintf(nm, sizeof nm, "%s", line + 4);
        for (n = (int)strlen(nm); n > 0 && (nm[n - 1] == '\n' || nm[n - 1] == '\r' || nm[n - 1] == ' '); n--) nm[n - 1] = 0;
        if (nm[0] && strlen(nm) <= 16) botset_add(nm, merge);   /* another machine's bot: kept in _bots.txt */
        return 1;
    }
    return 0;
}

/* a weapon of kind k seen lying at 'at' (line of sight) */
static void wsp_seen(int k, V3 at, DWORD now)
{
    WSpot *w;
    if (k < 0 || (s_wk[k].power < 0.3f && !(s_mp && wk_pull(k, 0) > 0.72f)) || !(w = wsp_find(k, at, 1))) return;
    if (!w->seen_t || now - w->seen_t > 60000) { w->count++; s_mem_dirty = 1; }
    if (w->taken_t && now - w->taken_t > 8000) {
        float secs = (now - w->taken_t) / 1000.0f;   /* back within this (it may have been back sooner, unseen) */
        w->resp = w->resp <= 0 || secs < w->resp ? secs : w->resp * 0.9f + secs * 0.1f;
        bot_log("[BOT] weapons: the %s at %.1f %.1f is back %.0f s after I took it (it comes back in about %.0f s)\n",
                wk_name(k), at.x, at.y, secs, w->resp);
        w->taken_t = 0; s_mem_dirty = 1;
    }
    w->seen_t = now;
}
/* it now holds kind k (just picked up): from a known spot here? the clock for its return starts */
static void wsp_taken(int k, V3 me, DWORD now)
{
    int i;
    for (i = 0; i < s_wsp_n; i++)
        if (s_wsp[i].k == k && dist3d(s_wsp[i].at, me) < 3.0f) {
            s_wsp[i].taken_t = now;
            bot_log("[BOT] weapons: took the %s from its spot%s\n", wk_name(k), s_wsp[i].resp > 0 ? "" : " (timing its return)");
            if (s_wsp[i].resp > 0) bot_log("[BOT] weapons: it should be back in about %.0f s: I'll be there\n", s_wsp[i].resp);
            return;
        }
}
/* power weapons: at the start of a match the nearest known one; later one coming back soon that it took before */
static int dm_power_goal(V3 me, DWORD now, V3 *g)
{
    static int going = -1, why;
    static DWORD said, wait_until;
    int i, pick = -1, w = 0;
    float bd = 1e9f;
    if (s_pick_idx != NONE_IDX) { going = -1; return 0; }
    if (going >= 0 && going < s_wsp_n) {
        WSpot *p = &s_wsp[going];
        if (p->k == s_cur_wk || p->k == s_oth_wk || now > wait_until) going = -1;
        else if (why == 1 && dist2d(me, p->at) < 2.5f) {   /* match start, there and nothing to pick up: someone was first */
            p->taken_t = now; going = -1;
            bot_log("[BOT] weapons: the %s spot is empty: someone got there first (timing its return)\n", wk_name(p->k));
        }
        else { *g = p->at; return 1; }   /* there: it waits on the spot for the weapon to come back */
    }
    going = -1;
    for (i = 0; i < s_wsp_n; i++) {
        WSpot *p = &s_wsp[i];
        float d = dist2d(p->at, me), due;
        if (s_wk[p->k].power < 0.45f || p->k == s_cur_wk || p->k == s_oth_wk || d > 60.0f) continue;
        if (tm_claimed(p->at, d, now)) continue;   /* a nearer teammate is going for it: split the power weapons */
        if (now - s_match_t < 30000 && p->count >= 2 && !p->taken_t) { if (d < bd) { bd = d; pick = i; w = 1; } continue; }
        if (!p->taken_t || p->resp <= 0) continue;
        due = p->taken_t + p->resp * 1000.0f;
        /* the guide: be there 10 s before it comes back */
        if ((float)now + 10000.0f + d * 150.0f >= due && (float)now < due + 15000.0f && d < bd) { bd = d; pick = i; w = 2; }
    }
    if (pick < 0) return 0;
    going = pick; why = w;
    wait_until = w == 1 ? now + 30000 : (DWORD)(s_wsp[pick].taken_t + s_wsp[pick].resp * 1000.0f) + 15000;
    if (now - said > 5000) {
        said = now;
        bot_log("[BOT] weapons: %s: going for the %s at %.1f %.1f (%.0f away)\n",
                why == 1 ? "match start" : "it comes back soon", wk_name(s_wsp[pick].k), s_wsp[pick].at.x, s_wsp[pick].at.y, bd);
    }
    *g = s_wsp[pick].at;
    return 1;
}

static void guns_file(int add)      /* add: this match goes in (each bot of this PC adds its own) */
{
    char path[MAX_PATH], line[200], key[32];
    FILE *f;
    float a, b;
    int i, k;
    mem_file(path, sizeof path, "_guns");
    mem_lock();
    memset(s_gun_k, 0, sizeof s_gun_k); memset(s_gun_d, 0, sizeof s_gun_d);
    if ((f = fopen(path, "r")) != NULL) {
        while (fgets(line, sizeof line, f)) if (sscanf(line, "gun %31s %f %f", key, &a, &b) == 3 && a >= 0 && b >= 0 && (k = wk_by_key(key)) >= 0) { s_gun_k[k] = a; s_gun_d[k] = b; }
        fclose(f);
    }
    if (add) {
        for (i = 0; i < WK_N; i++) { s_gun_k[i] = s_gun_k[i] * 0.98f + s_wk_kills[i]; s_gun_d[i] = s_gun_d[i] * 0.98f + s_wk_deaths[i]; }
        if ((f = fopen(path, "w")) != NULL) {
            fprintf(f, "# multiplayer: kills and deaths with each kind of gun, every map (written by the bots)\n");
            for (i = 0; i < WK_N; i++) if (s_gun_k[i] + s_gun_d[i] > 0.05f) fprintf(f, "gun %s %.2f %.2f\n", s_wk[i].key, s_gun_k[i], s_gun_d[i]);
            fclose(f);
        }
    }
    mem_unlock();
}
static void skill_load(void)
{
    char path[MAX_PATH], line[200];
    FILE *f;
    float v;
    mem_file(path, sizeof path, "_challenge");
    mem_lock();
    if ((f = fopen(path, "r")) != NULL) {
        while (fgets(line, sizeof line, f)) if (sscanf(line, "skill %f", &v) == 1 && v >= 0.0f && v <= 1.0f) s_skill_auto = v;
        fclose(f);
    }
    mem_unlock();
}
static int s_drive_dud, s_drv_bad; static DWORD s_drv_ms;      /* slayer: driving brought nothing this match: on foot; times stuck and time at the wheel since the last kill from it */
static int s_air_dud;      /* slayer: a Banshee brought nothing this match: on foot */
static void chal_match_start(DWORD now)
{
    int i;
    s_air_dud = 0; s_drive_dud = 0; s_drv_bad = 0; s_drv_ms = 0;
    s_vh_open = 1; s_match_t = now;
    s_vh_kills = s_vh_deaths = s_vb_kills = s_vb_deaths = s_vh_top = s_vh_mine = s_vh_n = s_vh_named = 0;
    s_vh_humans = 0;
    s_lvl_said = s_fix_match = 0;
    memset(s_up_t, 0, sizeof s_up_t);
    botset_load();
    skill_load();
    guns_file(0);
    skill_pick();
    for (i = 0; i < s_wsp_n; i++) s_wsp[i].taken_t = 0;
    /* the power weapons it knows from matches before: remembered as seen, so it goes for them when it wants one */
    for (i = 0; i < s_wsp_n && s_wseen_n < 12; i++) {
        WSeen *ws;
        if (s_wsp[i].count < 2) continue;
        ws = &s_wseen[s_wseen_n++];
        ws->k = s_wsp[i].k; ws->at = s_wsp[i].at; ws->t = now; ws->went = 0; ws->trip = 0;
    }
    bot_log("[BOT] challenge: match start, difficulty %s%s, skill %.2f (reaction %.0f ms, turn x%.2f, strafe every x%.2f, "
            "grenades every x%.2f, head aim +%.2f); %d weapon spots and %d bot names known\n", h2_bot_difficulty_name(s_diff),
            (g_h2_bot_difficulty & (g_h2_bot_difficulty - 1)) ? " (drawn from the list)" : "", s_skill, sk_react(), sk_turn(),
            sk_strafe(), sk_grenade(), sk_head(), s_wsp_n, s_botset_n);
}
/* the match is over: the record, the rivals, the skill */
static void chal_match_end(DWORD now, const char *why)
{
    char path[MAX_PATH], line[256];
    static char keep[80][200];
    FILE *f;
    int i, n = 0, hm = 0, hwins = 0, bwins = 0;
    float delta = 0, mins = (now - s_match_t) / 60000.0f;
    if (!s_vh_open) return;
    s_vh_open = 0;
    if (mins < 1.0f) return;   /* a scoreboard left over from the last map, not a match */
    for (i = 0; i < WK_N && !s_fix_match; i++) {   /* this match's weapon record goes on to the next one on this map */
        s_wrec_k[i] = s_wrec_k[i] * 0.9f + s_wk_kills[i];
        s_wrec_d[i] = s_wrec_d[i] * 0.9f + s_wk_deaths[i];
    }
    if (LEARN_ON && s_mp && !s_fix_match) guns_file(1);
    tm_match_end();
    s_mem_dirty = 1;
    if (!s_vh_named) {
        bot_log("[BOT] challenge: match over (%s, %.0f min): bots only (%d kills, %d deaths against bots); skill stays %.2f\n",
                why, mins, s_vb_kills, s_vb_deaths, s_skill);
        return;
    }
    /* humans out-scored this bot: harder; this bot out-scored them: a little easier (four bots: up to 4 steps a match).
     * A fixed difficulty: the learned level stays as it was, and its file is not written at all */
    if (s_vh_top > s_vh_mine) delta = s_vh_top >= s_vh_mine + 5 ? 0.02f : 0.01f;
    else if (s_vh_mine > s_vh_top) delta = -0.005f;
    if (s_fix_match) delta = 0;
    mem_file(path, sizeof path, "_challenge");
    mem_lock();
    if ((f = fopen(path, "r")) != NULL) {
        float v;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "skill %f", &v) == 1 && v >= 0.0f && v <= 1.0f) s_skill_auto = v;
            else if (!strncmp(line, "match ", 6)) {
                if (n == 80) { memmove(keep, keep + 1, sizeof keep[0] * 79); n--; }
                snprintf(keep[n++], sizeof keep[0], "%s", line);
            }
        }
        fclose(f);
    }
    if (!s_fix_match) s_skill = s_skill_auto = clampf(s_skill_auto + delta, 0.2f, 1.0f);
    if (!s_fix_match && (f = fopen(path, "w")) != NULL) {
        fprintf(f, "# Halo 2 bots against humans (written by the bots). skill: 0.2 easy, 0.5 the start, 1.0 the hardest fair level\n");
        fprintf(f, "skill %.3f\n", s_skill);
        for (i = n >= 79 ? n - 79 : 0; i < n; i++) fputs(keep[i], f);
        char me_nm[20];
        snprintf(me_nm, sizeof me_nm, "%s", s_my_slot >= 0 ? dm_name(s_my_slot) : "?");
        for (i = 0; me_nm[i]; i++) if (me_nm[i] == ' ') me_nm[i] = '_';
        fprintf(f, "match %s %s %d %d %d %d %d %.1f\n", s_mem_map[0] ? s_mem_map : "?", me_nm,
                s_vh_mine, s_vh_top, s_vh_n, s_vh_kills, s_vh_deaths, mins);
        fclose(f);
    }
#if BOT_PAD == 0
    if (!s_fix_match) hub_push("_challenge", path);
#endif
    /* each human's record against the bots, all matches */
    mem_file(path, sizeof path, "_rivals");
    {
        static struct { char name[17]; int k, d, m; } r[128];
        int rn = 0, j;
        if ((f = fopen(path, "r")) != NULL) {
            while (fgets(line, sizeof line, f) && rn < 128) {
                int a, b, c, off = 0;
                if (sscanf(line, "rival %d %d %d %n", &a, &b, &c, &off) == 3 && off) {
                    char *e = line + off + strlen(line + off);
                    while (e > line + off && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
                    snprintf(r[rn].name, 17, "%s", line + off); r[rn].k = a; r[rn].d = b; r[rn].m = c; rn++;
                }
            }
            fclose(f);
        }
        for (i = 0; i < s_vh_n; i++) {
            for (j = 0; j < rn && strcmp(r[j].name, s_vh[i].name); j++) {}
            if (j == rn) { if (rn == 128) continue; snprintf(r[rn].name, 17, "%s", s_vh[i].name); r[rn].k = r[rn].d = r[rn].m = 0; rn++; }
            r[j].k += s_vh[i].k; r[j].d += s_vh[i].d; r[j].m++;
        }
        if ((f = fopen(path, "w")) != NULL) {
            fprintf(f, "# each human against the bots: rival <bot kills on them> <their kills on bots> <bot-matches> <name>\n");
            for (j = 0; j < rn; j++) fprintf(f, "rival %d %d %d %s\n", r[j].k, r[j].d, r[j].m, r[j].name);
            fclose(f);
#if BOT_PAD == 0
            hub_push("_rivals", path);
#endif
        }
    }
    mem_unlock();
    /* the last matches against humans (all bots on this PC): who came out on top */
    for (i = n > 19 ? n - 19 : 0; i < n; i++) {
        int mine, top;
        char m[64], b[32];
        if (sscanf(keep[i], "match %63s %31s %d %d", m, b, &mine, &top) == 4) { hm++; if (top > mine) hwins++; else if (mine > top) bwins++; }
    }
    hm++; if (s_vh_top > s_vh_mine) hwins++; else if (s_vh_mine > s_vh_top) bwins++;
    bot_log("[BOT] challenge: match over (%s, %.0f min): me %d, best human %d; against humans %d kills, %d deaths (bots: %d kills, %d deaths); "
            "skill %+.2f -> %.2f. Last %d bot-results against humans: humans ahead %d, bot ahead %d\n", why, mins, s_vh_mine, s_vh_top,
            s_vh_kills, s_vh_deaths, s_vb_kills, s_vb_deaths, delta, s_skill, hm, hwins, bwins);
    for (i = 0; i < s_vh_n; i++) bot_log("[BOT] challenge: vs %s this match: I killed them %d times, they killed me %d times\n", s_vh[i].name, s_vh[i].k, s_vh[i].d);
}
/* it died (detected at the respawn): who killed it, from the scoreboard; 'when' is the last moment it was alive */
static void chal_died(DWORD when, DWORD now)
{
    int i, j, best = -1;
    long bd = 4000;
    (void)now;
    if (!s_mp) return;
    for (i = 0; i < DM_P; i++) {
        if (i == s_my_slot || s_score[i] < 0) continue;
        for (j = 0; j < 2; j++) {
            long dt = (long)(s_up_t[i][j] - when);
            if (!s_up_t[i][j] || dt < -1500 || dt > 3000) continue;
            if (labs(dt) < bd) { bd = labs(dt); best = i; }
        }
    }
    if (best < 0) { bot_log("[BOT] challenge: died, nobody's score went up (a fall or my own grenade)\n"); return; }
    if (dm_human(best)) {
        DmKnow *k = &s_dk[best];
        long ago = (long)(when - k->known_t);
        int v = vh_index(best);
        s_vh_deaths++;
        if (v >= 0) s_vh[v].d++;
        if (k->known_t && ago > -500 && ago < 4000) {
            mem_spot(SPOT_HKILL, k->known);
            bot_log("[BOT] challenge: killed by %s (human) from %.1f %.1f %.1f: remembering that spot\n", dm_name(best), k->known.x, k->known.y, k->known.z);
        } else bot_log("[BOT] challenge: killed by %s (human), never saw where from\n", dm_name(best));
    } else {
        s_vb_deaths++;
        bot_log("[BOT] challenge: killed by %s (bot)\n", dm_name(best));
    }
}

/* the scoreboard, once a second: who leads by how much, and so which plan */
/* ---- team play (2026-12-19, the user: team bots that play as a team, built on the team strategy guide, that tell
 * each other where they are and what they are doing). A team game: bit 0 of the variant's flags (game options + 0x184; the variant is at +0x13C: its built-in list index
 * byte at +3, name at +4, engine at +0x44 (1 flag, 2 slayer, 3 oddball, 4 king, 8 territories, 9 assault; checked in each),
 * flags at +0x48, score limit at +0x50; Slayer 2/0xFDA, Team Slayer 2/0xFDB, checked 2026-12-19);
 * each player's team: player record + 0xC0 (also while dead). Teammates are never targets, and grenades are not
 * thrown at them.
 * The team board (g_h2_tboard): one copy for all the bots in this game (pads 0-3). Each bot writes its own line every
 * step: where it is, its role, what it is doing, whom it is shooting, where it is going. And its callouts: each enemy
 * it sees, has on the tracker or hears, by team. A callout reaches the teammates 0.6 s later (a voice callout), and
 * only what that bot itself knew. Teammates' places are known to everyone (the game shows teammates).
 * From the guide (priors; its own record on each map overrides them):
 * - roles: the first bot of a team plays the power weapons and map control, the second backs it up (support), the
 *   third is a slayer, the fourth backs up the third. Partners: 1+2, 3+4; a bot with no bot partner pairs with the
 *   nearest teammate. Never fight alone: off its partner by more than the tether, it regroups.
 * - focus fire: an enemy a teammate is shooting counts nearer; trade kills: the enemy that just killed a teammate
 *   (its score went up as the teammate died) is the first target for 8 s, and a bot near the death goes there.
 * - power weapons: split, not two bots for one weapon (the nearer one takes it); be there 10 s before it comes back.
 * - the score: ahead by 5, the team holds its learned setups (where its kills came with a teammate near) and does
 *   not chase across the map; behind by 5, it hunts the enemy team's best player; last one alive: it hides and
 *   fights only with the advantage until a teammate is back.
 * Learned (map file "team" line, x0.9 a match, like wrec): kills and deaths with a teammate within 15 and alone. When
 * it does better alone on a map, the tether grows; spots "team_setup" (kills with a teammate near) and "team_alone"
 * (deaths with no teammate within 20). ---- */
#ifdef H2_BOT_REMOTE
/* a stop takes ~0.2 s longer to arrive (it ran off Lockout's walkways 4 times in 5 minutes): farther ahead the faster it
 * goes. A fixed 1.5 held it at the foot of a narrow ramp for 90 s */
static float s_edge_ahead = 0.9f;
#define EDGE_AHEAD s_edge_ahead
#define NO_EDGE_OK (now >= s_no_edge_until)
#else
#define EDGE_AHEAD 0.9f
#define NO_EDGE_OK (now >= s_no_edge_until)
#endif
#define TB_N 8      /* the four pads and h2_bot_remote.c .. h2_bot_remote4.c */
#define TB_TEAMS 8
enum { TA_NONE, TA_ROAM, TA_FIGHT, TA_POWER, TA_WEAPON, TA_REGROUP, TA_HOLD, TA_HIDE, TA_HUNT, TA_TRADE, TA_OBJ, TA_N };
static const char *s_ta_names[TA_N] = { "-", "roaming", "fighting", "going for a power weapon", "getting a weapon", "regrouping",
                                        "holding a setup", "hiding (last one alive)", "hunting", "trading a teammate's death", "playing the objective" };
enum { TR_POWER, TR_SUPPORT, TR_SLAYER, TR_N };
static const char *s_tr_names[TR_N] = { "power weapons and map control", "support", "slayer" };
typedef struct { int on, slot, team, role, act, tgt; V3 at, goal; float shield; DWORD t; uint32_t unit; } TBot;
typedef struct { V3 at; DWORD t; uint32_t unit; int src, by; } TCall;
typedef struct { V3 at; DWORD t, until; } TPush;      /* the team's way across a big map */
typedef struct { TBot bot[TB_N]; TCall call[TB_TEAMS][DM_P]; TPush push[TB_TEAMS]; } TBoard;
#if BOT_PAD == 0
TBoard g_h2_tboard;
#else
extern TBoard g_h2_tboard;
#endif
enum { TS_EVEN, TS_AHEAD, TS_BEHIND };
static int s_tm_rank;   /* its place among this team's bots here (0 first) */
static int s_tm_last, s_tm_state = TS_EVEN, s_tm_role = -1, s_tm_act = TA_NONE, s_tm_partner = -1, s_trade_slot = -1;
static int s_tm_mates, s_tm_alive, s_tm_hold = -1;
static DWORD s_trade_t, s_tm_goal_t;
static V3 s_tm_me, s_tm_goal, s_tm_died_at;
static float s_tm_near = 1e9f;                 /* the nearest live teammate */
static int s_tm_kp, s_tm_dp, s_tm_ka, s_tm_da;     /* this match */

static const char *dm_src(int src) { return src == 1 ? "seen" : src == 2 ? "on the tracker" : src == 4 ? "called out by a teammate" : "heard"; }
static int tm_slot_team(int slot)
{
    uint32_t e = dm_datum(slot);
    return e && MEM16(e) ? (int16_t)MEM16(e + 0xC0) : -1;
}
static const char *tm_color(int team)
{
    static const char *tn[] = { "red", "blue", "yellow", "green", "purple", "orange", "brown", "pink" };
    return team >= 0 && team < 8 ? tn[team] : "?";
}
static uint32_t tm_slot_obj(int slot)   /* its live body, 0 if dead */
{
    uint32_t e = dm_datum(slot), o;
    if (!e || !MEM16(e) || !(o = object_ptr(MEM32(e + 0x2C)))) return 0;
    return MEMF(o + 0xEC) > 0.0f || MEMF(o + 0xF0) > 0.0f ? o : 0;
}
static V3 tm_obj_at(uint32_t o) { return v3_at(o + (MEM32(o + 0x14) != NONE_IDX ? 0x30 : 0x64)); }
/* the tether: off its partner by more than this, it regroups. The guide says pairs; its own record decides how tight */
static float tm_tether(void)
{
    float n = s_tm_pk + s_tm_pd + s_tm_ak + s_tm_ad, pr, ar;
    if (n < 6.0f) return 15.0f;
    pr = (s_tm_pk + 1.0f) / (s_tm_pd + 1.0f); ar = (s_tm_ak + 1.0f) / (s_tm_ad + 1.0f);
    return pr >= ar ? 15.0f : ar > pr * 1.5f ? 30.0f : 22.0f;
}
/* a sighting for the teammates (dm_aware): src 1 seen, 2 tracker, 3 heard */
static void tm_spot(int slot, uint32_t unit, V3 at, int src, DWORD now)
{
    TCall *c;
    if (!s_team || s_tm_my < 0 || s_tm_my >= TB_TEAMS || slot < 0 || slot >= DM_P) return;
    c = &g_h2_tboard.call[s_tm_my][slot];
    if (c->by == BOT_PAD || now - c->t > 300 || src <= c->src) { c->at = at; c->t = now; c->unit = unit; c->src = src; c->by = BOT_PAD; }
}
static void tm_match_end(void)
{
    if (!s_fix_match) {
        s_tm_pk = s_tm_pk * 0.9f + s_tm_kp; s_tm_pd = s_tm_pd * 0.9f + s_tm_dp;
        s_tm_ak = s_tm_ak * 0.9f + s_tm_ka; s_tm_ad = s_tm_ad * 0.9f + s_tm_da;
    }
    if (s_tm_kp + s_tm_dp + s_tm_ka + s_tm_da)
        bot_log("[BOT] team: this match %d kills / %d deaths with a teammate near, %d / %d alone (learned on this map: %.1f/%.1f paired, %.1f/%.1f alone; tether %.0f)\n",
                s_tm_kp, s_tm_dp, s_tm_ka, s_tm_da, s_tm_pk, s_tm_pd, s_tm_ak, s_tm_ad, tm_tether());
    s_tm_kp = s_tm_dp = s_tm_ka = s_tm_da = 0;
}
/* its own kill (dm_scores) or death (bot_step): paired or alone, learned */
static void tm_result(int kill, V3 at)
{
    if (!s_team) return;
    if (kill) {
        if (s_tm_near < 20.0f) { s_tm_kp++; mem_spot(SPOT_TSETUP, at); } else s_tm_ka++;
    } else {
        if (s_tm_near < 20.0f) s_tm_dp++; else { s_tm_da++; mem_spot(SPOT_TALONE, at); }
    }
}
/* the score as a team (dm_scores): 1 if it set the plan */
static int tm_strategy(int hw)
{
    int sum[TB_TEAMS] = { 0 }, i, mine, other = -1000, ot = -1, top = -1, topv = -1000, was = s_tm_state, d, strat;
    if (!s_team || s_tm_my < 0 || s_tm_my >= TB_TEAMS) return 0;
    for (i = 0; i < hw && i < DM_P; i++) {
        int t = tm_slot_team(i);
        if (s_score[i] < 0 || t < 0 || t >= TB_TEAMS) continue;
        sum[t] += s_score[i];
        if (t != s_tm_my && s_score[i] > topv) { topv = s_score[i]; top = i; }
    }
    mine = sum[s_tm_my];
    for (i = 0; i < TB_TEAMS; i++) if (i != s_tm_my && sum[i] > other) { other = sum[i]; ot = i; }
    d = mine - other;
    {   /* ahead / behind: 5 in a 50-kill game; a tenth of the score limit in any game (3-flag CTF: 1, 60 s king: 6) */
        uint32_t go = MEM32(0x4F3218), lim = go ? MEM32(go + 0x18C) : 0;
        int on = lim > 0 && lim < 100000 ? (int)(lim + 5) / 10 : 5, off;
        if (on < 1) on = 1;
        off = on * 3 / 5; if (off < 1) off = 1;
        s_tm_state = d >= (was == TS_AHEAD ? off : on) ? TS_AHEAD : d <= (was == TS_BEHIND ? -off : -on) ? TS_BEHIND : TS_EVEN;
    }
    s_lead_slot = s_tm_state == TS_BEHIND ? top : -1;
    s_lead_by = d < 0 ? -d : d;
    strat = s_tm_state == TS_BEHIND ? (s_tm_role == TR_SUPPORT ? DM_PICK : DM_HUNT) : DM_TIGHT;
    {   /* the team score whenever it changes (20 s apart at most) */
        static int sm = -1, so = -1;
        static DWORD st;
        if ((mine != sm || other != so) && GetTickCount() - st > 20000) {
            sm = mine; so = other; st = GetTickCount();
            bot_log("[BOT] team: score %d to %d (%s)\n", mine, other, s_tm_state == TS_AHEAD ? "ahead" : s_tm_state == TS_BEHIND ? "behind" : "close");
        }
    }
    if (s_tm_state != was || strat != s_dm_strat) {
        static const char *tn[] = { "red", "blue", "yellow", "green", "purple", "orange", "brown", "pink" };
        bot_log("[BOT] team: score %s %d, %s %d (we are %s): %s\n", tn[s_tm_my], mine, ot >= 0 ? tn[ot] : "?", other, tn[s_tm_my],
                s_tm_state == TS_AHEAD ? "ahead: holding our setups together, no chasing across the map" :
                s_tm_state == TS_BEHIND ? (strat == DM_HUNT ? "behind: hunting their best player together" : "behind: picking off the others while my partner hunts") :
                "close game: pairs, focus fire, trade kills");
        s_hide = -1; s_hot = -1;
    }
    s_dm_strat = strat;
    return 1;
}
/* each step in a team game: the board, the teammates, callouts, trades */
static void tm_tick(V3 me, uint32_t mine_idx, int tgt_slot, float shield, DWORD now)
{
    static int was_alive[DM_P], was_last = -1, said_role = -1;
    static DWORD died_t[DM_P], board_said;
    TBot *b = &g_h2_tboard.bot[BOT_PAD];
    int i, rank = 0, nbots = 0, mates = 0, alive = 0, pslot = -1;
    float pd = 1e9f;
    s_tm_me = me;
    if (!s_team || s_my_slot < 0 || s_tm_my < 0 || s_tm_my >= TB_TEAMS) { b->on = 0; return; }
    b->on = 1; b->slot = s_my_slot; b->team = s_tm_my; b->role = s_tm_role; b->act = tgt_slot >= 0 ? TA_FIGHT : s_tm_act;
    b->tgt = tgt_slot; b->at = me; b->goal = s_tm_goal; b->shield = shield; b->t = now; b->unit = mine_idx;
    /* role: its place among this team's bots on the board */
    for (i = 0; i < TB_N; i++) {
        TBot *o = &g_h2_tboard.bot[i];
        if (!o->on || o->team != s_tm_my || now - o->t > 3000) continue;
        if (i < BOT_PAD) rank++;
        nbots++;
    }
    s_tm_role = rank == 0 ? TR_POWER : rank == 2 ? TR_SLAYER : TR_SUPPORT;
    s_tm_rank = rank;
    if (s_tm_role != said_role) {
        said_role = s_tm_role;
        bot_log("[BOT] team: %d bot(s) on my team here; my role: %s\n", nbots, s_tr_names[s_tm_role]);
    }
    /* partner: the bot next to it in the pairs (1+2, 3+4), else the nearest live teammate */
    {
        int want = rank ^ 1, r = 0;
        for (i = 0; i < TB_N; i++) {
            TBot *o = &g_h2_tboard.bot[i];
            if (!o->on || o->team != s_tm_my || now - o->t > 3000) continue;
            if (r++ == want && i != BOT_PAD && tm_slot_obj(o->slot)) pslot = o->slot;
        }
    }
    s_tm_near = 1e9f;
    for (i = 0; i < DM_P; i++) {
        uint32_t o;
        int al;
        if (i == s_my_slot || tm_slot_team(i) != s_tm_my || s_score[i] < 0) { was_alive[i] = 0; continue; }
        mates++;
        o = tm_slot_obj(i); al = o != 0;
        if (al) {
            float d = dist3d(tm_obj_at(o), me);
            alive++;
            if (d < s_tm_near) s_tm_near = d;
            if (pslot < 0 && d < pd) { pd = d; s_tm_partner = i; }
        }
        if (was_alive[i] && !al) {   /* a teammate just died */
            int j;
            died_t[i] = now;
            s_tm_died_at = g_h2_tboard.bot[0].at;   /* replaced below with its last place, if known */
            for (j = 0; j < TB_N; j++) if (g_h2_tboard.bot[j].on && g_h2_tboard.bot[j].slot == i) s_tm_died_at = g_h2_tboard.bot[j].at;
        }
        was_alive[i] = al;
        /* who killed it: the enemy whose score went up within 2.5 s of the death */
        if (died_t[i] && now - died_t[i] < 4000) {
            int j, k = -1;
            for (j = 0; j < DM_P; j++)
                if (tm_slot_team(j) != s_tm_my && s_up_t[j][0] && (LONG)(s_up_t[j][0] - died_t[i]) > -2500 && (LONG)(s_up_t[j][0] - died_t[i]) < 2500) k = j;
            if (k >= 0) {
                s_trade_slot = k; s_trade_t = now; died_t[i] = 0;
                bot_log("[BOT] team: %s was killed by %s: trading (%s is my first target for 8 s)\n", dm_name(i), dm_name(k), dm_name(k));
            }
        } else died_t[i] = 0;
    }
    if (pslot >= 0) s_tm_partner = pslot;
    else if (!alive) s_tm_partner = -1;
    s_tm_mates = mates; s_tm_alive = alive;
    /* last one alive: only with two or more teammates down (2026-12-19 test: in a 2 v 2 it hid every time its partner
     * died, half the match, 3 kills in 6 minutes; a respawn is a few seconds) */
    s_tm_last = mates >= 2 && alive == 0;
    if (s_tm_last != was_last) {
        if (was_last >= 0) bot_log(s_tm_last ? "[BOT] team: I am the last one alive: hiding, fighting only with the advantage until a teammate is back\n"
                                             : "[BOT] team: a teammate is back: playing together again\n");
        was_last = s_tm_last; s_hide = -1;
    }
    /* callouts: what the teammates knew, 0.6 s on */
    for (i = 0; i < DM_P; i++) {
        TCall *c = &g_h2_tboard.call[s_tm_my][i];
        DmKnow *k = &s_dk[i];
        static DWORD said_t;
        if (!c->t || c->by == BOT_PAD || now - c->t < 600 || now - c->t > 8000 || tm_slot_team(i) == s_tm_my) continue;
        if (k->known_t && (LONG)(k->known_t - c->t) >= 0) continue;
        if (k->unit && k->unit != c->unit) { k->seen_t = k->fired_t = k->went_t = 0; k->wpn = NONE_IDX; }
        k->unit = c->unit; k->known = c->at; k->known_t = c->t; k->src = 4;
        if (now - said_t > 6000) {
            said_t = now;
            bot_log("[BOT] team: %s calls out %s at %.1f %.1f %.1f (%s)\n", dm_name(g_h2_tboard.bot[c->by].slot), dm_name(i), c->at.x, c->at.y, c->at.z,
                    c->src == 1 ? "seen" : c->src == 2 ? "on the tracker" : "heard");
        }
    }
    if (now - board_said > 30000) {   /* what it knows of its teammates, now and then */
        char line[300];
        int o = 0;
        board_said = now;
        for (i = 0; i < TB_N && o < 260; i++) {
            TBot *t = &g_h2_tboard.bot[i];
            if (i == BOT_PAD || !t->on || t->team != s_tm_my || now - t->t > 3000) continue;
            o += snprintf(line + o, sizeof line - o, "%s%s (%s) %s at %.0f %.0f", o ? "; " : "", dm_name(t->slot),
                          t->role >= 0 && t->role < TR_N ? s_tr_names[t->role] : "?", t->act >= 0 && t->act < TA_N ? s_ta_names[t->act] : "?", t->at.x, t->at.y);
        }
        bot_log("[BOT] team: me %s, %s; %d teammate(s), %d alive%s%s; partner %s\n", s_tr_names[s_tm_role], s_ta_names[b->act], mates, alive,
                o ? "; board: " : "", o ? line : "", s_tm_partner >= 0 ? dm_name(s_tm_partner) : "none");
    }
}
/* how much nearer an enemy counts (dm_bonus): focus fire and trades */
static float tm_bonus(int sl, DWORD now)
{
    float b = 0;
    int i;
    if (!s_team) return 0;
    if (sl == s_trade_slot && now - s_trade_t < 8000) b += 8.0f;
    for (i = 0; i < TB_N; i++) {
        TBot *o = &g_h2_tboard.bot[i];
        if (i != BOT_PAD && o->on && o->team == s_tm_my && o->tgt == sl && now - o->t < 1000) { b += 6.0f; break; }
    }
    return b;
}
/* another bot of its team is going for the power weapon at p and is nearer to it */
static int tm_claimed(V3 p, float my_d, DWORD now)
{
    int i;
    if (!s_team) return 0;
    for (i = 0; i < TB_N; i++) {
        TBot *o = &g_h2_tboard.bot[i];
        if (i == BOT_PAD || !o->on || o->team != s_tm_my || now - o->t > 2000 || o->act != TA_POWER) continue;
        if (dist3d(o->goal, p) < 3.0f && dist2d(o->at, p) <= my_d) return 1;
    }
    return 0;
}
/* a big map with nobody about: the whole team goes over to where enemies were seen on the far side. Left alone each bot looked at places within
 * 40 of it, was called back at 30, and both teams stayed home (2026-12-30 Coagulation, 180 long: 15 kills in 8 minutes). A small map
 * has no place 45 away, so nothing changes there. An enemy seen, heard or called out ends it for that bot */
static int tm_push(V3 me, DWORD now, V3 *g)
{
    static DWORD first, last_call;
    TPush *p;
    DWORD seen;
    int j, tot = 0, pick, best = -1;
    if (!s_team || s_ob_mode || s_tm_my < 0 || s_tm_my >= TB_TEAMS || s_tm_last) return 0;
    if (!last_call || now - last_call > 8000) first = now;
    last_call = now;
    seen = first;
    for (j = 0; j < DM_P; j++) if (s_dk[j].known_t && (LONG)(s_dk[j].known_t - seen) > 0) seen = s_dk[j].known_t;
    p = &g_h2_tboard.push[s_tm_my];
    if (p->until && (LONG)(p->until - now) > 0 && (LONG)(p->until - now) <= 90000) {
        if (now - seen < 6000) return 0;
        if (dist2d(p->at, me) < 8.0f) { p->until = now; return 0; }
        *g = p->at; s_tm_act = TA_ROAM;
        return 1;
    }
    if (now - seen < (s_tm_state == TS_AHEAD ? 25000u : 12000u) || (p->t && now - p->t < 20000)) return 0;
    for (pick = -1; pick < 1; pick++) {
        int left = pick < 0 ? 0 : rand() % (tot ? tot : 1);
        if (pick == 0 && !tot) break;
        for (j = 0; j < s_spot_n; j++) {
            Spot *sp = &s_spots[j]; V3 at = v3(sp->x, sp->y, sp->z);
            if (sp->kind != SPOT_ENEMY || dist2d(at, me) < 45.0f || (p->t && dist2d(at, p->at) < 40.0f) || nav_find(at, 4.0f, 2.0f) < 0) continue;
            if (pick < 0) tot += sp->count + 1; else if ((left -= sp->count + 1) < 0) { best = j; break; }
        }
    }
    if (best < 0) { p->t = now; return 0; }
    p->at = v3(s_spots[best].x, s_spots[best].y, s_spots[best].z); p->t = now; p->until = now + 75000;
    bot_log("[BOT] team push: nobody seen for %lu s: all of us to %.1f %.1f (%.0f away, enemies seen there %d times)\n", (unsigned long)((now - seen) / 1000), p->at.x, p->at.y,
            dist2d(p->at, me), s_spots[best].count);
    *g = p->at; s_tm_act = TA_ROAM;
    return 1;
}
/* where to go as a team (dm_goal, after the power weapons): 1 with *g set */
static int tm_goal(V3 me, DWORD now, V3 *g)
{
    static DWORD said;
    static int said_k;
    int k = 0;
    if (!s_team) return 0;
    /* a trade: near where a teammate just died, go at its killer */
    if (s_trade_slot >= 0 && now - s_trade_t < 6000 && dist2d(me, s_tm_died_at) < 20.0f) {
        DmKnow *kk = &s_dk[s_trade_slot];
        *g = kk->known_t && now - kk->known_t < 4000 ? kk->known : s_tm_died_at;
        s_tm_act = TA_TRADE; k = 1;
    }
    if (!k && tm_push(me, now, g)) { s_tm_goal = *g; return 1; }
    /* regroup with its partner (the power player waits less: its partner follows it) */
    if (!k && s_tm_partner >= 0) {
        uint32_t po = tm_slot_obj(s_tm_partner);
        float teth = tm_tether() * (s_tm_role == TR_POWER ? 2.5f : 1.0f);
        if (po) {
            V3 pa = tm_obj_at(po);
            if (dist2d(pa, me) > teth) { *g = pa; s_tm_act = TA_REGROUP; k = 2; }
        }
    }
    /* ahead: hold a learned setup (kills came there with a teammate near) */
    if (!k && s_tm_state == TS_AHEAD) {
        int i, best = -1;
        float bs = 1e9f;
        if (s_tm_hold >= 0 && (s_tm_hold >= s_spot_n || s_spots[s_tm_hold].kind != SPOT_TSETUP)) s_tm_hold = -1;
        if (s_tm_hold < 0 || now - s_tm_goal_t > 45000) {
            for (i = 0; i < s_spot_n; i++) {
                Spot *sp = &s_spots[i];
                float d = dist2d(v3(sp->x, sp->y, 0), me), sc;
                if (sp->kind != SPOT_TSETUP || sp->count < 2 || d > 40.0f || fabsf(sp->z - me.z) > 8.0f) continue;
                if (nav_find(v3(sp->x, sp->y, sp->z), 4.0f, 2.0f) < 0) continue;
                sc = d - 3.0f * sp->count + (i == s_tm_hold ? 15.0f : 0.0f);
                if (sc < bs) { bs = sc; best = i; }
            }
            if (best >= 0 && best != s_tm_hold) { s_tm_hold = best; s_tm_goal_t = now; }
        }
        if (s_tm_hold >= 0) {
            Spot *sp = &s_spots[s_tm_hold];
            *g = v3(sp->x, sp->y, sp->z); s_tm_act = TA_HOLD; k = 3;
        }
    }
    if (k) {
        s_tm_goal = *g;
        if (k != said_k && now - said > 4000) {
            said = now;
            if (k == 1) bot_log("[BOT] team: going to trade %s's kill at %.1f %.1f\n", dm_name(s_trade_slot), g->x, g->y);
            else if (k == 2) bot_log("[BOT] team: %.0f from %s (tether %.0f): regrouping\n", dist2d(*g, me), dm_name(s_tm_partner), tm_tether());
            else bot_log("[BOT] team: ahead: holding our setup at %.1f %.1f (kills there with a teammate %d times)\n", g->x, g->y, s_spots[s_tm_hold].count);
        }
    }
    said_k = k;
    return k != 0;
}

static void dm_scores(uint32_t mine_idx, DWORD now)
{
    static DWORD t;
    uint32_t size, hw, data, i;
    int top = -1, topv = -1000, second = -1000, sum = 0, n = 0, was = s_dm_strat, ksum = 0;
    if (now - t < 1000) return;
    t = now;
    if (!pool(0x4F54F4, &size, &hw, &data)) return;
    if (hw > DM_P) hw = DM_P;
    {   /* its own slot: the game's local player slot for this pad (players globals 0x4F54F0 +0xC, as find_units).
         * 2026-12-09 a test PC 12-bot run: matched by unit index alone, about 1 read in 7 named another player as "me"
         * (a bot still dead at a match start has a stale unit index that comes back as someone else's body) */
        uint32_t g = MEM32(0x4F54F0), pidx = MY_PLAYER(g);
        if (pidx != NONE_IDX && (pidx & 0xFFFF) < hw && MEM16(data + (pidx & 0xFFFF) * size)) {
            if (s_my_slot >= 0 && s_my_slot != (int)(pidx & 0xFFFF))
                bot_log("[BOT] slayer: my scoreboard slot is %u, not %d\n", pidx & 0xFFFF, s_my_slot);
            s_my_slot = (int)(pidx & 0xFFFF);
        }
    }
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size;
        int v;
        if (!MEM16(e)) { s_score[i] = s_kills[i] = -1; continue; }
        /* its own slot, once per match: a dead bot's old unit index comes back as someone else's new body (auto142:
         * Sgt Hornet took itself for Captain) */
        if (s_my_slot < 0 && mine_idx != NONE_IDX && MEM32(e + 0x2C) == mine_idx) s_my_slot = (int)i;
        {   /* objective games: the slayer table is NULL; the game engine's own globals (0x52D8A0) keep the players'
             * scores the same way (2026-12-19 king: hill seconds; territories: points; lo 16 bits) */
            uint32_t sb = s_ob_mode ? 0 : MEM32(0x52D898);   /* objective games: a slayer pointer left from before is stale */
            if (sb < 0x80000000u) { sb = ob_engine_globals(); v = sb ? (int32_t)(MEM32(sb + 0x20C + i * 0x1C) & 0xFFFF) : -1; }
            else v = (int32_t)MEM32(sb + 0x20C + i * 0x1C);
        }
        if (v < 0 || v > 9999) {
            static DWORD bad_t;
            if (now - bad_t > 60000) {
                uint32_t eg = ob_engine_globals();
                bad_t = now;
                bot_log("[BOT] slayer: no score for slot %u (table %08X, engine %08X: %08X %08X %08X): playing it as a tight game\n", i, MEM32(0x52D898), eg,
                        eg >= 0x80000000u && eg < 0x84000000u ? MEM32(eg + 0x20C + i * 0x1C) : 0, eg >= 0x80000000u && eg < 0x84000000u ? MEM32(eg + 0x20C + i * 0x1C + 4) : 0,
                        eg >= 0x80000000u && eg < 0x84000000u ? MEM32(eg + 0x3CC) : 0);
                bot_log("[BOT] slayer: engine pointers 52D888..52D8AC: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X; variant engine %u\n",
                        MEM32(0x52D888), MEM32(0x52D88C), MEM32(0x52D890), MEM32(0x52D894), MEM32(0x52D898), MEM32(0x52D89C),
                        MEM32(0x52D8A0), MEM32(0x52D8A4), MEM32(0x52D8A8), MEM32(0x52D8AC), MEM32(0x4F3218) ? MEM32(MEM32(0x4F3218) + 0x180) : 0);
            }
            v = 0;
        }
        {   /* a kill (who killed whom) */
            int kn = dm_kills((int)i);
            if (kn >= 0 ? s_kills[i] >= 0 && kn > s_kills[i] : !s_ob_mode && s_score[i] >= 0 && v > s_score[i]) { s_up_t[i][1] = s_up_t[i][0]; s_up_t[i][0] = now; }
            s_kills[i] = kn; if (kn > 0) ksum += kn;
        }
        s_score[i] = v; sum += v; n++;
        if (v > topv) { second = topv; topv = v; top = (int)i; } else if (v > second) second = v;
    }
    if (n < 2) return;
    {   /* its own kills: the weapon in its hands gets them */
        static int mine_was = -1;
        int mv = s_my_slot >= 0 ? s_kills[s_my_slot] : -1, counted = mv >= 0;
        if (!counted && !s_ob_mode && s_my_slot >= 0) mv = s_score[s_my_slot];
        if (!s_last_kill_t) s_last_kill_t = now;
        if (mv >= 0 && mine_was >= 0 && mv > mine_was && mv - mine_was < 5) {
            if (s_cur_wk >= 0) s_wk_kills[s_cur_wk] += mv - mine_was;
            tm_result(1, s_tm_me);
            if (now - s_in_veh_t < 1500) { s_veh_kills += mv - mine_was; bot_log("[BOT] vehicles: a kill from a vehicle (%d kills, %d deaths in vehicles this match)\n", s_veh_kills, s_veh_deaths); }
            s_last_kill_t = now;
            if (s_tgt_slot >= 0 && now - s_tgt_slot_t < 3000) {
                if (dm_human(s_tgt_slot)) {
                    int hv = vh_index(s_tgt_slot);
                    s_vh_kills++;
                    if (hv >= 0) s_vh[hv].k++;
                    bot_log("[BOT] challenge: killed %s (human): %d kills, %d deaths against humans this match\n", dm_name(s_tgt_slot), s_vh_kills, s_vh_deaths);
                } else s_vb_kills++;
            }
            bot_log("[BOT] weapons: a kill with the %s (%d kills, %d deaths with it this match)\n", wk_name(s_cur_wk),
                    s_cur_wk >= 0 ? s_wk_kills[s_cur_wk] : 0, s_cur_wk >= 0 ? s_wk_deaths[s_cur_wk] : 0);
        }
        mine_was = mv;
    }
    /* scores back down: a new match. Not any drop: a suicide (-1) or a player leaving takes a little off the total
     * (2026-12-09 auto173: "match over" after 3 and 1 minutes on a test PC) */
    /* 2026-12-19 team test: a suicide early on (3 -> 2) was taken for a new match. A new match puts every score back
     * to 0; a big drop late (players leaving) still counts */
    if ((sum < s_score_sum && (sum == 0 || (s_score_sum >= 6 && sum * 3 < s_score_sum))) || (s_ob_mode && !ksum && s_kill_sum > 0)) {
        memset(s_dk, 0, sizeof s_dk); s_hide = -1; s_hot = -1;
        chal_match_end(now, "a new match");
        s_my_slot = -1;
        wk_reset(now);
        chal_match_start(now);
        bot_log("[BOT] slayer: new match (scores back to 0, table %08X): what I knew of the others is forgotten\n", MEM32(0x52D898));
    }
    s_score_sum = sum; s_kill_sum = ksum;
    h2_bot_difficulty_follow(0);
    if (!s_vh_open) chal_match_start(now);
    else if (s_diff_from != g_h2_bot_difficulty) {   /* the setting changed during the match: a new level now */
        skill_load();                                /* the learned level, for auto */
        skill_pick();
        bot_log("[BOT] challenge: the difficulty changed during the match: now %s, skill %.2f (reaction %.0f ms)\n",
                h2_bot_difficulty_name(s_diff), s_skill, sk_react());
        s_lvl_said = 0;
    }
    if (s_my_slot >= 0) botset_add(dm_name(s_my_slot), 1);   /* its own name: a bot (for the other bots on this PC) */
    if (!s_lvl_said && s_my_slot >= 0 && strcmp(dm_name(s_my_slot), "?")) {
        /* who has which level, once a match: the match start line comes before the bot knows its own slot, so it
         * cannot name the bot; this one can (grep "[BOT] level:" over the bot logs for the whole lobby) */
        int t = s_team ? tm_slot_team(s_my_slot) : -1;
        if (s_team && (t < 0 || t >= 8)) t = s_tm_my;   /* a joining PC's bots: the slot has no team there, the team code knows it */
        s_lvl_said = 1;
        bot_log("[BOT] level: %s%s%s is %s this match (skill %.2f)\n", dm_name(s_my_slot), t >= 0 ? " on " : "",
                t >= 0 ? tm_color(t) : "", h2_bot_difficulty_name(s_diff), s_skill);
    }
    {   /* the humans in this match and the best human score */
        static char said[160];
        char who[160];
        int h = 0, o = 0;
        who[0] = 0;
        for (i = 0; i < hw; i++)
            if (dm_human((int)i)) {
                h++; vh_index((int)i);
                if (s_score[i] > s_vh_top) s_vh_top = s_score[i];
                if (o < 140) o += snprintf(who + o, sizeof who - o, "%s%s", o ? ", " : "", dm_name((int)i));
            }
        s_vh_humans = h;
        if (h) s_vh_named = 1;
        if (s_my_slot >= 0 && s_score[s_my_slot] >= 0) s_vh_mine = s_score[s_my_slot];
        if (strcmp(who, said)) {
            snprintf(said, sizeof said, "%s", who);
            bot_log("[BOT] challenge: humans in this match: %s\n", h ? who : "none (bots only)");
        }
    }
    if (tm_strategy((int)hw)) return;   /* a team game: the plan goes by the team scores */
    s_lead_by = topv - second;
    s_lead_slot = s_lead_by > 0 ? top : -1;
    if (s_lead_by >= (s_dm_strat == DM_TIGHT ? 5 : 3))
        s_dm_strat = top == s_my_slot ? DM_LEADER : (BOT_PAD & 1) ? DM_PICK : DM_HUNT;
    else s_dm_strat = DM_TIGHT;
    if (s_dm_strat != was) {
        char b[200];
        int o = 0;
        for (i = 0; i < hw && o < 170; i++)
            if (s_score[i] >= 0) o += sprintf(b + o, "%s%s %d", o ? ", " : "", dm_name((int)i), s_score[i]);
        bot_log("[BOT] slayer: scoreboard %s (me: %s; %s leads by %d): %s\n", b, dm_name(s_my_slot),
                s_lead_slot >= 0 ? dm_name(s_lead_slot) : "nobody", s_lead_by, s_dm_names[s_dm_strat]);
        s_hide = -1; s_hot = -1;
    }
}

/* how open it is to another weapon right now (0..1), and why */
static float dm_openness(DWORD now, const char **why)
{
    float o = 0.12f + 0.06f * (BOT_PAD & 3);   /* each bot its own curiosity: 0.12 to 0.30 */
    int i, top = 0, mine = s_my_slot >= 0 ? s_score[s_my_slot] : 0;
    *why = "just curious";
    if (s_solo) { *why = "a better weapon"; return 0.5f; }
    for (i = 0; i < DM_P; i++) if (s_score[i] > top) top = s_score[i];
    if (top - mine >= 6) { o += 0.45f; *why = "well behind on the scoreboard"; }
    else if (top - mine >= 3) { o += 0.30f; *why = "behind on the scoreboard"; }
    if (s_cur_wk >= 0 && s_wk_deaths[s_cur_wk] >= s_wk_kills[s_cur_wk] + 2) { o += 0.30f; *why = "my weapon isn't working for me"; }
    if (s_last_kill_t && now - s_last_kill_t > 120000) { o += 0.20f; *why = "no kill in 2 minutes"; }
    if (s_dm_strat == DM_LEADER) { o *= 0.5f; *why = "I lead: what I have works"; }
#ifdef H2_BOT_REMOTE
    o = 0.5f; *why = "a better weapon";     /* wk_pull leaves the weak ones out */
#endif
    return o > 1.0f ? 1.0f : o;
}

/* struggling: go to a weapon it saw earlier that pulls more than its own */
static int dm_weapon_goal(V3 me, DWORD now, V3 *g)
{
    static int going = -1;
    static DWORD said;
    const char *why;
    float open = dm_openness(now, &why), best = 0.0f;
    int i, pick = -1;
    int calm = s_mp && open < 0.45f;
    if (s_dm_strat == DM_LEADER || (open < 0.45f && !calm) || s_pick_idx != NONE_IDX) { going = -1; return 0; }
    if (calm) { best = 0.15f; if (now - s_visible_t < 3000) { going = -1; return 0; } }
    if (going >= 0 && going < s_wseen_n) {
        if (dist2d(me, s_wseen[going].at) < 2.5f) { s_wseen[going].went = now; going = -1; return 0; }   /* there: the pickup takes it if it's still there */
        if (now - s_wseen[going].trip < 30000) { *g = s_wseen[going].at; return 1; }
        s_wseen[going].went = now;      /* 30 s and not there: another time */
        bot_log("[BOT] weapons: didn't get to the %s in 30 s: leaving it for now\n", wk_name(s_wseen[going].k));
    }
    going = -1;
    for (i = 0; i < s_wseen_n; i++) {
        const WSeen *w = &s_wseen[i];
        float d = dist2d(me, w->at), sc;
        if (w->k == s_cur_wk || w->k == s_oth_wk || now - w->t > 300000 || (w->went && now - w->went < 60000) || d > (calm ? 20.0f : 45.0f) || d < 2.5f) continue;
        sc = wk_pull(w->k, 1) - wk_pull(s_cur_wk, 0) - d * 0.005f;
        if (sc > best) { best = sc; pick = i; }
    }
    if (pick < 0) return 0;
    going = pick;
    s_wseen[pick].trip = now;
    if (now - said > 5000) {
        said = now;
        bot_log("[BOT] weapons: %s (open %.2f): heading for the %s I saw at %.1f %.1f %.1f instead of carrying on with the %s\n",
                why, open, wk_name(s_wseen[pick].k), s_wseen[pick].at.x, s_wseen[pick].at.y, s_wseen[pick].at.z, wk_name(s_cur_wk));
    }
    *g = s_wseen[pick].at;
    return 1;
}

static void dm_style(int slot, DmKnow *k)
{
    int st;
    if (k->obs < 8) return;
    /* with some give, so a reading near the line doesn't flip back and forth */
    if (k->approach > (k->style == 1 ? 0.6f : 0.9f)) st = 1;
    else if (k->still > (k->style == 2 ? 0.4f : 0.55f)) st = 2;
    else st = 3;
    if (st != k->style) {
        k->style = st;
        bot_log("[BOT] slayer: %s plays like a %s (comes at me %.1f/s, stands still %.0f%% of the time, %d looks): %s\n",
                dm_name(slot), s_dm_styles[st], k->approach, k->still * 100.0f, k->obs,
                st == 1 ? "I stand my ground and shoot and grenade as they come, no charging at them" :
                st == 2 ? "I don't walk at them head on: grenade their spot or leave them for later" : "fight them normally");
    }
}

/* the motion tracker's range, from the game's HUD data */
static float tracker_range(void)
{
    uint32_t h = MEM32(0x51DF94);
    float r = h ? MEMF(h + 0x290) : 0;
    return r > 1.0f && r < 40.0f ? r : 8.0f;
}
/* where it thinks someone is that it only has on the tracker or hears, twice a second: a few degrees and a tenth of the
 * distance off (heard: more), and at the height last seen, or its own */
static V3 dm_guess(DmKnow *k, V3 at, V3 eye, int track, DWORD now)
{
    float dx = at.x - eye.x, dy = at.y - eye.y, h = sqrtf(dx * dx + dy * dy), b = atan2f(dy, dx);
    float w = track ? 0.14f : 0.35f, u = rand() / (float)RAND_MAX * 2 - 1, v = rand() / (float)RAND_MAX * 2 - 1;
    k->off_b = k->off_b * 0.6f + u * w * 0.6f;
    k->off_d = k->off_d * 0.6f + v * (track ? 0.1f : 0.25f) * 0.6f;
    b += k->off_b; h *= 1 + k->off_d;
    return v3(eye.x + cosf(b) * h, eye.y + sinf(b) * h, (k->seen_t && now - k->seen_t < 6000) || (k->floor_t && now - k->floor_t < 6000) ? k->seen_z : eye.z - 0.2f);
}
/* drops the players it can't know about; places it only remembers become the remembered place (not in view) */
static int dm_aware(Enemy *en, int n, V3 eye, V3 fwd, DWORD now)
{
    int i, m = 0;
    for (i = 0; i < n; i++) {
        Enemy e = en[i];
        DmKnow *k;
        float dx, dy, dz, dd, c, dt;
        int fired, view, track, heard;
        if (e.slot < 0 || e.slot >= DM_P) { en[m++] = e; continue; }
        k = &s_dk[e.slot];
        if (k->unit != e.unit) {   /* respawned: a new body somewhere else, nothing known of it */
            k->unit = e.unit; k->known_t = k->seen_t = k->fired_t = k->went_t = 0; k->pos = e.at; k->pos_t = now;
            k->speed = 0; k->vel = v3(0, 0, 0); k->wpn = NONE_IDX; k->rounds = 0;
        }
        dt = (now - k->pos_t) / 1000.0f;
        if (dt >= 0.25f) {
            k->vel = v3((e.at.x - k->pos.x) / dt, (e.at.y - k->pos.y) / dt, 0);
            k->speed = sqrtf(k->vel.x * k->vel.x + k->vel.y * k->vel.y);
            k->pos = e.at; k->pos_t = now;
        }
        {   /* a shot: rounds in its weapon went down (energy weapons don't count rounds: not heard) */
            uint32_t wi, w = current_weapon(e.obj, &wi);
            if (w) {
                int r = (int16_t)MEM16(w + 0x22C);
                if (wi == k->wpn && r < k->rounds) k->fired_t = now;
                k->wpn = wi; k->rounds = r;
            }
        }
        fired = k->fired_t && now - k->fired_t < 800;
        dx = e.at.x - eye.x; dy = e.at.y - eye.y; dz = e.at.z - eye.z;
        dd = sqrtf(dx * dx + dy * dy + dz * dz);
        c = dd > 0.01f ? (dx * fwd.x + dy * fwd.y + dz * fwd.z) / dd : 1.0f;
        view = e.los == 1 && (c > 0.54f || e.d < 4.0f);
        track = sqrtf(dx * dx + dy * dy) < tracker_range() && (k->speed > 1.6f || fired);
        heard = fired && e.d < 45.0f;
#ifdef H2_BOT_REMOTE
        /* the sight ray flickers in a fight (a rail, a ledge, a grenade): someone just seen is still followed */
        if (!view && k->seen_t && now - k->ray_t < 450 && e.d < 12.0f && (c > 0.3f || e.d < 4.0f)) { e.los = 1; view = 1; }
        else if (view) k->ray_t = now;
        {
            static DWORD said;
            if (e.d < 12.0f && now - said >= 200) { said = now; bot_log("[BOT] rm: d %.1f ray %d in view %d cos %.2f tracker %d\n", e.d, en[i].los, view, c, track); }
        }
#endif
        if (view) {
            if (now - k->style_t >= 500) {   /* style: a sample every 0.5 s in view */
                float tx = -dx, ty = -dy, tn = sqrtf(tx * tx + ty * ty);
                if (tn > 0.5f && k->seen_t && now - k->seen_t < 1000) {
                    float cl = (k->vel.x * tx + k->vel.y * ty) / tn;
                    k->approach += (cl - k->approach) * 0.1f;
                    k->still += ((k->speed < 0.5f ? 1.0f : 0.0f) - k->still) * 0.1f;
                    k->obs++;
                    dm_style(e.slot, k);
                }
                k->style_t = now;
            }
            k->seen_t = now; k->known = e.at; k->known_t = now; k->src = 1; k->seen_z = e.at.z; k->guess_t = k->near_t = k->floor_t = 0;
            tm_spot(e.slot, e.unit, e.at, 1, now);
            en[m++] = e;
            continue;
        }
        if (track || heard) {
            k->src = track ? 2 : 3;
            /* on top of it on the tracker and not to be seen for 1.5 s: then it is on another floor */
            if (!track || sqrtf(dx * dx + dy * dy) > 3.0f) k->near_t = 0;
            else if (!k->near_t) k->near_t = now;
            else if (now - k->near_t > 1500) { k->floor_t = now; k->seen_z = e.at.z; }
            if (!k->guess_t || now - k->guess_t >= 500) { k->guess_t = now; k->known = dm_guess(k, e.at, eye, track, now); }
            k->known_t = now;
            tm_spot(e.slot, e.unit, k->known, k->src, now);
        }
        if (k->known_t && now - k->known_t < 6000) {
            e.at = k->known; e.d = dist3d(e.at, eye); e.los = 0;
            en[m++] = e;
        }
    }
    return m;
}

/* it faces me (its aim within ~37 degrees of me): a player sees where someone looks */
static int dm_facing(const Enemy *t, V3 eye)
{
    V3 a = v3_at(t->obj + 0x15C);
    float dx = eye.x - t->at.x, dy = eye.y - t->at.y, dz = eye.z - t->at.z, n = sqrtf(dx * dx + dy * dy + dz * dz);
    if (n < 0.5f) return 1;
    return (a.x * dx + a.y * dy + a.z * dz) / n > 0.8f;
}
/* busy with someone else: in view, not facing me, firing */
static int dm_busy(const Enemy *t, V3 eye, DWORD now)
{
    if (t->slot < 0 || t->slot >= DM_P || t->los != 1) return 0;
    return !dm_facing(t, eye) && s_dk[t->slot].fired_t && now - s_dk[t->slot].fired_t < 1500;
}
/* how much nearer (units) it counts when picking the target */
/* solo: the last seconds before a death, sampled 5 times a second (what killed it) */
static struct { DWORD t; float sh, body, d; V3 at; int kind, seen; } s_sd[24];
static int s_sd_n;
static void solo_sample(V3 me, float sh, float body, const Enemy *t, int seen, DWORD now)
{
    int k = s_sd_n % 24;
    if (s_sd_n && now - s_sd[(s_sd_n - 1) % 24].t < 200) return;
    s_sd[k].t = now; s_sd[k].sh = sh; s_sd[k].body = body; s_sd[k].at = me; s_sd[k].d = t ? t->d : -1; s_sd[k].seen = seen;
    s_sd[k].kind = t ? enemy_kind(t->obj) : -1; s_sd_n++;
}
static void solo_death_log(DWORD now)
{
    int i;
    for (i = s_sd_n > 24 ? s_sd_n - 24 : 0; i < s_sd_n; i++)
        bot_log("[BOT] died: %.1f s before: at %.1f %.1f %.1f, shields %.2f body %.2f, enemy kind %d at %.1f (%s)\n", (now - s_sd[i % 24].t) / 1000.0f,
                s_sd[i % 24].at.x, s_sd[i % 24].at.y, s_sd[i % 24].at.z, s_sd[i % 24].sh, s_sd[i % 24].body, s_sd[i % 24].kind, s_sd[i % 24].d,
                s_sd[i % 24].seen ? "in view" : "not in view");
    s_sd_n = 0;
}
static float dm_bonus(const Enemy *t, V3 eye, DWORD now)
{
    float b = 0;
    int sl = t->slot;
    if (s_solo) return t->los == 1 && MEMF(t->obj + 0xF0) <= 0.05f && enemy_kind(t->obj) == EK_ELITE ? 4.0f : 0.0f;   /* finish an Elite whose shields are down */
    if (sl < 0 || sl >= DM_P) return 0;
    if (s_dm_strat == DM_HUNT && sl == s_lead_slot) b += 10.0f;
    if (s_dm_strat == DM_PICK && sl == s_lead_slot) b -= 6.0f;
    if (t->los == 1) {
        if (MEMF(t->obj + 0xF0) < 0.3f) b += s_dm_strat == DM_PICK ? 6.0f : 3.0f;   /* shields popped: the cleanup */
        if (dm_busy(t, eye, now)) b += s_dm_strat == DM_PICK ? 5.0f : 2.0f;         /* fighting someone else */
    } else if (s_dk[sl].style == 2) b -= 5.0f;                                        /* a camper out of sight */
    return b + tm_bonus(sl, now) + ob_bonus(sl);
}
/* the leader takes a fight only with a clear advantage */
static int dm_advantage(const Enemy *t, V3 eye, float sh)
{
    float ts = MEMF(t->obj + 0xF0);
    if (t->d < 8.0f) return 1;                       /* in my face: fight */
    if (ts < 0.3f && sh > 0.6f) return 1;            /* its shields are down, mine are up */
    if (sh > 0.8f && !dm_facing(t, eye)) return 1;   /* it hasn't seen me */
    return 0;
}
/* the plan's say over the mode (lead order in a deathmatch); -1: the usual */
static int dm_mode(Enemy *target, Enemy *hidden, V3 me, V3 eye, float shield, DWORD now)
{
    static uint32_t said_u;
    static int said_k;
    int k = 0, r = -1;
    Enemy *who = target ? target : hidden;
    if (s_dm_strat == DM_LEADER || s_tm_last) {   /* the leader, or the last one of its team alive */
        if (target && dm_advantage(target, eye, shield)) { k = 1; r = BOT_ATTACK; }
        else if (target) { k = 2; r = BOT_AUTO; }
        else if (s_hide >= 0 && dist2d(me, v3(s_nav[s_hide].x, s_nav[s_hide].y, 0)) < 2.5f) {
            s_hold_pos = v3(s_nav[s_hide].x, s_nav[s_hide].y, s_nav[s_hide].z); s_hold_set = 1; k = 3; r = BOT_HOLD;
        } else { k = 4; r = BOT_LEAD; }
    } else if (target && target->slot >= 0 && target->slot < DM_P && s_dk[target->slot].style == 1 && target->d < 15.0f && shield > 0.25f) {
        k = 5; r = BOT_AUTO;
    } else if (!target && hidden && hidden->slot >= 0 && hidden->slot < DM_P && s_dk[hidden->slot].style == 2) {
        k = 6; r = BOT_LEAD;
    }
    static DWORD said_t;
    if (k && (k != said_k || (who && who->unit != said_u)) && (now - said_t > 3000 || k == 3 || said_k == 3)) {
        said_t = now;
        static const char *t[] = { "", "I lead, but I have the advantage on %s: taking the fight",
                                   "I lead and %s sees me, no advantage: fighting back from here, not pushing",
                                   "I lead: at my hiding spot, back to the wall, waiting%s",
                                   "I lead: going to a hiding spot%s",
                                   "%s rushes: standing my ground, letting them come to my gun",
                                   "%s camps out of sight: not walking at them, going elsewhere" };
        char b[160];
        snprintf(b, sizeof b, t[k], k == 3 || k == 4 ? "" : who ? dm_name(who->slot) : "?");
        bot_log("[BOT] slayer: %s\n", b);
        said_k = k; said_u = who ? who->unit : 0;
    }
    if (!k) said_k = 0;
    return r;
}
/* where to go with nobody known: the leader to a hiding spot; the hunters to the leader's last known place; the rest
 * to a fight seen or heard lately, else the map's hot spots (where enemies were seen most, learned over the matches) */
/* a hot spot's pull: enemy sightings; with humans in the match, where humans were seen counts three times */
static int hot_w(const Spot *sp)
{
    if (sp->kind == SPOT_ENEMY && sp->count >= 2) return sp->count;
    if (sp->kind == SPOT_HSEEN && s_vh_humans && sp->count >= 2) return sp->count * 3;
    return 0;
}
/* ---- objectives (2026-12-19, the user's team guide and Halopedia's game type pages): capture the flag, oddball,
 * king of the hill, territories, assault. Where things are:
 *   the map's netgame markers: the scenario tag (group 'scnr' in the tag table at 0x4F0414), block at +0x118
 *     (count, pointer), 32 bytes each: position +0, type short +16, team +18 (8: none), id +20.
 *     Types: 0 flag spawn, 1 flag return, 2 bomb spawn, 3 bomb plant, 4 ball spawn, 10 territory (points by id),
 *     11-20 hills (each hill a ring of points). Checked on Midship: 8 points round each base hill, 14 round the top.
 *   the flag, ball and bomb are weapons: objects\weapons\multiplayer\flag\flag, ball\ball, assault_bomb\assault_bomb;
 *     carried: parent (+0x14) is the carrier's body.
 * They show on everyone's screen (waypoints), so the bots may know where they are and who carries them. Guide advice
 * goes in as the starting plan; what each bot does well on a map (ball hold spots, hills that score) is learned. ---- */
enum { OB_NONE, OB_CTF, OB_BALL, OB_KING, OB_TERR, OB_BOMB };
static const char *s_ob_names[] = { "none", "capture the flag", "oddball", "king of the hill", "territories", "assault" };
typedef struct { V3 c; float r; int type, team, id; } ObZone;
typedef struct { uint32_t idx; int kind, team, slot, mine; V3 at; } ObItem;   /* kind: 1 flag, 2 ball, 3 bomb */
static ObZone s_ob_z[32];
static ObItem s_ob_it[6];
static int s_ob_nz, s_ob_ni, s_ob_hide, s_ob_hill = -1, s_ob_terr = -1;
static DWORD s_ob_hill_t, s_ob_terr_t, s_ob_bad_t[32];
static char s_ob_map[64];
/* territories its team holds, shared by the bots on this PC: the time it was taken (0: not ours). Taken: a bot of the
 * team held it 10 s while the team's score went up; lost: an enemy seen inside it */
#if BOT_PAD == 0
DWORD g_h2_terr_own[8][32];
#else
extern DWORD g_h2_terr_own[8][32];
#endif

static uint32_t ob_scnr(void)
{
    uint32_t tt = MEM32(0x4F0414), k;
    for (k = 0; tt && k < 20000; k++)
        if (MEM32(tt + k * 16) == 0x73636E72u) return MEM32(tt + k * 16 + 8);
    return 0;
}
/* the flags and bombs seen on this map and whose they are (object index -> team) */
static uint32_t s_ob_seen_idx[6];
static int s_ob_seen_team[6];
static DWORD s_ob_seen_t[6];
/* the map's markers, once a map */
static void ob_load(void)
{
    uint32_t d, n, p, i;
    V3 sum[32];
    int cnt[32];
    if (!strcmp(s_ob_map, s_mem_map)) return;
    snprintf(s_ob_map, sizeof s_ob_map, "%s", s_mem_map);
    s_ob_nz = 0; s_ob_hill = s_ob_terr = -1;
    /* object indexes start over on each map: an old entry gave a flag the last map's team (2026-12-23 Burial Mounds:
     * both flags red's, so red only defended and blue went for its own) */
    memset(s_ob_seen_idx, 0, sizeof s_ob_seen_idx);
    memset(s_ob_bad_t, 0, sizeof s_ob_bad_t);
    memset(g_h2_terr_own, 0, sizeof g_h2_terr_own);
    if (!(d = ob_scnr()) || (n = MEM32(d + 0x118)) == 0 || n > 400 || !(p = MEM32(d + 0x11C))) return;
    memset(cnt, 0, sizeof cnt);
    for (i = 0; i < n; i++) {
        uint32_t e = p + i * 32;
        int ty = (int16_t)MEM16(e + 16), tm = (int16_t)MEM16(e + 18), id = (int16_t)MEM16(e + 20), z;
        V3 at = v3(MEMF(e), MEMF(e + 4), MEMF(e + 8));
        if (ty < 0 || ty > 20 || (ty >= 5 && ty <= 9)) continue;
        for (z = 0; z < s_ob_nz; z++)   /* one zone a hill (type), a territory (id) or a point */
            if (s_ob_z[z].type == ty && (ty >= 11 || (ty == 10 && s_ob_z[z].id == id))) break;
        if (z == s_ob_nz || ty < 10) {
            if (s_ob_nz >= 32) continue;
            z = s_ob_nz++;
            s_ob_z[z].type = ty; s_ob_z[z].team = tm; s_ob_z[z].id = id; s_ob_z[z].r = 0;
            sum[z] = v3(0, 0, 0); cnt[z] = 0;
        }
        sum[z].x += at.x; sum[z].y += at.y; sum[z].z += at.z; cnt[z]++;
    }
    for (i = 0; i < (uint32_t)s_ob_nz; i++) {
        ObZone *z = &s_ob_z[i];
        uint32_t j;
        z->c = v3(sum[i].x / cnt[i], sum[i].y / cnt[i], sum[i].z / cnt[i]);
        if (z->type < 10) continue;
        for (j = 0; j < n; j++) {   /* its size: the farthest of its points */
            uint32_t e = p + j * 32;
            int ty = (int16_t)MEM16(e + 16), id = (int16_t)MEM16(e + 18 + 2);
            float dd;
            if (ty != z->type || (ty == 10 && id != z->id)) continue;
            dd = dist2d(v3(MEMF(e), MEMF(e + 4), 0), z->c);
            if (dd > z->r) z->r = dd;
        }
        if (z->r < 2.0f) z->r = 2.0f;   /* a territory of one or two points: a circle round the first */
    }
    {
        int h = 0, t = 0;
        for (i = 0; i < (uint32_t)s_ob_nz; i++) { if (s_ob_z[i].type >= 11) h++; else if (s_ob_z[i].type == 10) t++; }
        bot_log("[BOT] objectives: %s: %d hills, %d territories, %d flag/bomb/ball points\n", s_mem_map, h, t, s_ob_nz - h - t);
    }
}
static int ob_point(int type, int team)
{
    int i;
    for (i = 0; i < s_ob_nz; i++) if (s_ob_z[i].type == type && (team < 0 || s_ob_z[i].team == team)) return i;
    return -1;
}
/* the game type when no flag, ball or bomb is out: king of the hill or territories (see ob_variant_mode) */
static int ob_variant_mode(void)
{
    uint32_t go = MEM32(0x4F3218), e = go ? MEM32(go + 0x180) : 0;
    return e == 1 ? OB_CTF : e == 3 ? OB_BALL : e == 4 ? OB_KING : e == 8 ? OB_TERR : e == 9 ? OB_BOMB : OB_NONE;   /* 2 slayer, 5 juggernaut */
}
/* the slot whose body is object index u, or -1 */
static int ob_slot_of(uint32_t u)
{
    int s;
    for (s = 0; s < DM_P; s++) { uint32_t e = dm_datum(s); if (e && MEM16(e) && MEM32(e + 0x2C) == u) return s; }
    return -1;
}
static int human_aboard(uint32_t veh)      /* a human sits in this vehicle too */
{
    int k; uint32_t e, o;
    for (k = 0; k < DM_P; k++)
        if (dm_human(k) && (e = dm_datum(k)) && MEM16(e) && (o = object_ptr(MEM32(e + 0x2C))) && MEM32(o + 0x14) == veh) return 1;
    return 0;
}
/* the flag, ball and bomb now: where, who carries it, whose it is (a flag or bomb: the team of the spawn it was first
 * seen at, kept by its object index) */
static void ob_scan(uint32_t mine_idx, DWORD now)
{
    static DWORD t;
    DWORD gap;
    uint32_t *seen_idx = s_ob_seen_idx;
    int *seen_team = s_ob_seen_team;
    DWORD *seen_t = s_ob_seen_t;
    uint32_t size, hw, data, i;
    int n = 0, carry = 0, flags = 0, balls = 0, bombs = 0;
    if (now - t < 300) return;
    gap = now - t;
    t = now;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && n < 6; i++) {
        uint32_t e = data + i * size, obj, par;
        const char *nm;
        int kind, k;
        ObItem *it;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)(s_weapon_type >= 0 ? s_weapon_type : 2) || !(obj = MEM32(e + 8))) continue;
        nm = tag_name(MEM32(obj));
        if (!strstr(nm, "weapons\\multiplayer\\")) continue;
        kind = strstr(nm, "\\flag\\") ? 1 : strstr(nm, "\\ball\\") ? 2 : strstr(nm, "assault_bomb") ? 3 : 0;
        if (!kind) continue;
        it = &s_ob_it[n++];
        it->idx = ((uint32_t)MEM16(e) << 16) | i; it->kind = kind;
        par = MEM32(obj + 0x14);
        it->slot = par != NONE_IDX ? ob_slot_of(par) : -1;
        it->mine = par != NONE_IDX && par == mine_idx;
        it->at = par != NONE_IDX && object_ptr(par) ? v3_at(object_ptr(par) + 0x64) : v3_at(obj + 0x64);
        if (it->mine) carry = kind;
        if (kind == 1) flags++; else if (kind == 2) balls++; else bombs++;
        it->team = -1;
        if (kind != 2) {
            for (k = 0; k < 6; k++) if (seen_idx[k] == it->idx) { it->team = seen_team[k]; seen_t[k] = now; break; }
            if (it->team < 0) {
                int z = -1, j;
                float bd = 4.0f;
                if (kind == 1 && it->slot >= 0 && s_team && tm_slot_team(it->slot) >= 0) {
                    /* first seen carried: nobody carries their own flag, so it is the other team's (2026-12-20: a
                     * flag first seen in a carrier's hands by its owner's base was taken for the base's) */
                    for (j = 0; j < s_ob_nz; j++) if (s_ob_z[j].type == 0 && s_ob_z[j].team != tm_slot_team(it->slot)) { z = j; break; }
                } else
                for (j = 0; j < s_ob_nz; j++)
                    if (s_ob_z[j].type == (kind == 1 ? 0 : 2) && dist3d(s_ob_z[j].c, it->at) < bd) { bd = dist3d(s_ob_z[j].c, it->at); z = j; }
                if (z >= 0) {
                    it->team = s_ob_z[z].team;
                    bot_log("[BOT] objectives: the %s at %.1f %.1f %.1f is team %d's (my team %d)\n", kind == 1 ? "flag" : "bomb", it->at.x, it->at.y, it->at.z, it->team, s_tm_my);
                    /* the entry seen longest ago (2026-12-20: once 6 were used, each new one went to the last entry and
                     * the two live flags took turns there, labelled again every 0.3 s) */
                    int old = 0;
                    for (k = 1; k < 6; k++) if (!seen_idx[k] || (seen_idx[old] && seen_t[k] < seen_t[old])) { old = k; if (!seen_idx[k]) break; }
                    seen_idx[old] = it->idx; seen_team[old] = it->team; seen_t[old] = now;
                }
            }
        }
    }
    s_ob_ni = n;
    if (s_ob_carry == 1 && !carry && s_ob_mode == OB_CTF) {   /* lost it at our own flag: a capture (the CTF score can't be read) */
        int home = ob_point(0, s_tm_my);
        /* not after a gap: a death is only seen at the respawn, often near our flag (2026-12-20: 4 of 6 "captures"
         * were deaths) */
        if (home >= 0 && gap < 1500 && dist3d(s_tm_me, s_ob_z[home].c) < 4.0f) {
            bot_log("[BOT] objectives: captured their flag (%.1f from our flag)\n", dist3d(s_tm_me, s_ob_z[home].c));
            s_obl_carry_ok = 1;
        }
    }
    if (gap > 1500 && s_obl_guard >= 0) { obl_result(OBL_GUARD, s_obl_guard, 0, "I died while it was planted"); s_obl_guard = -1; }
    if (carry && !s_ob_carry && carry != 2) { s_obl_carry_ok = 0; s_obl_home = -1; s_obl_route = obl_pick(OBL_ROUTE); }
    if (!carry && s_ob_carry && s_ob_carry != 2) {
        const char *why = s_obl_carry_ok ? (s_ob_carry == 1 ? "captured" : "got it onto their plant spot") : gap > 1500 ? "died carrying it" : "lost it on the way";
        obl_result(OBL_ROUTE, s_obl_route, s_obl_carry_ok, why);
        if (s_obl_home >= 0) obl_result(OBL_HOME, s_obl_home, s_obl_carry_ok, why);
        s_obl_home = -1; s_obl_route = 1;
    }
    if (carry != s_ob_carry) bot_log("[BOT] objectives: %s the %s\n", carry ? "I have" : "I no longer have", carry == 1 || s_ob_carry == 1 ? "flag" : carry == 2 || s_ob_carry == 2 ? "ball" : "bomb");
    if (!carry && s_ob_carry) {   /* 2026-12-20: why it was dropped */
        char b[400]; int o = 0, j, alive = mine_idx != NONE_IDX && object_ptr(mine_idx);
        for (j = 1; j <= 128 && o < 360; j++) {
            unsigned r = (s_btn_ri - j) & 127;
            if (!s_btn_ring[r].t || now - s_btn_ring[r].t > 2000) break;
            if (j == 1 || s_btn_ring[r].a != s_btn_ring[(r + 1) & 127].a || s_btn_ring[r].d != s_btn_ring[(r + 1) & 127].d) o += snprintf(b + o, sizeof b - o, " -%lums:%02X/%02X", (unsigned long)(now - s_btn_ring[r].t), s_btn_ring[r].a, s_btn_ring[r].d);
        }
        b[o] = 0;
        for (j = 0; j < n; j++) if (s_ob_it[j].kind == s_ob_carry)
            bot_log("[BOT] objectives: drop check: it is now at %.1f %.1f %.1f, carrier slot %d; me %s; buttons (analog/digital) changes in the last 2 s, newest first:%s\n",
                    s_ob_it[j].at.x, s_ob_it[j].at.y, s_ob_it[j].at.z, s_ob_it[j].slot, alive ? "alive" : "dead", o ? b : " none");
    }
    s_ob_carry = carry;
    if (carry) s_ob_x = 0;   /* got it: X again would drop it */
    {
        int mode = ob_variant_mode();
        (void)flags; (void)balls; (void)bombs;
        if (mode != s_ob_mode) {
            bot_log("[BOT] objectives: the game is %s\n", s_ob_names[mode]);
            s_ob_mode = mode; s_ob_hill = s_ob_terr = -1;
            s_obl_guard = s_obl_home = -1; s_obl_route = 1;   /* a new game: nothing to score from the last one */
        }
    }
}
static ObItem *ob_item(int kind, int team)
{
    int i;
    for (i = 0; i < s_ob_ni; i++) if (s_ob_it[i].kind == kind && (team < 0 || s_ob_it[i].team == team)) return &s_ob_it[i];
    return NULL;
}
static int ob_enemy_slot(int sl) { return sl >= 0 && sl != s_my_slot && (!s_team || tm_slot_team(sl) != s_tm_my); }
/* a spot inside a zone, a little apart for each pad (four bots on one point block each other) */
static V3 ob_in(const ObZone *z)
{
    float a = BOT_PAD * 1.5708f + 0.6f, r = z->r * 0.45f;
    return v3(z->c.x + cosf(a) * r, z->c.y + sinf(a) * r, z->c.z);
}
/* inside: within the outline and on its floor (2.5 up counted a bot on the floor under a raised territory as in it:
 * it stood there the whole of a 2026-12-19 Land Grab test and never looked for the way up) */
static int ob_inside(V3 p, const ObZone *z) { return dist2d(p, z->c) < z->r * 0.9f && p.z - z->c.z > -1.2f && p.z - z->c.z < 2.0f; }
/* the live hill: king of the hill's globals (0x52D8A0) hold its outline from +0x64, x/y pairs, the count at +0x60
 * (2026-12-19 Team King on Midship: 8 pairs round the top hill; all 0 before the match). The hill it outlines: the
 * map's hill whose middle is nearest. -1: not readable */
static int ob_live_hill(void)
{
    uint32_t eg = MEM32(0x52D8A0), n, i;
    float x = 0, y = 0, bd = 6.0f;
    int z, best = -1;
    if (eg < 0x80000000u || eg > 0x84000000u) return -1;
    n = MEM32(eg + 0x60);
    if (n < 3 || n > 32) return -1;
    for (i = 0; i < n; i++) {
        float px = MEMF(eg + 0x64 + i * 8), py = MEMF(eg + 0x68 + i * 8);
        if (!(fabsf(px) < 3000.0f && fabsf(py) < 3000.0f)) return -1;
        x += px; y += py;
    }
    x /= (float)n; y /= (float)n;
    for (z = 0; z < s_ob_nz; z++)
        if (s_ob_z[z].type >= 11 && dist2d(s_ob_z[z].c, v3(x, y, 0)) < bd) { bd = dist2d(s_ob_z[z].c, v3(x, y, 0)); best = z; }
    return best;
}
/* the hill (or territory) it goes for. King: the live hill as the game keeps it (ob_live_hill); if that can't be read,
 * the way a player learns it: standing in a hill with no enemy there, its own score goes up, or it doesn't (5 s, then
 * left for 25 s). Territories: one bot a territory, held 25 s, then the next (who owns which isn't read yet). */
static int ob_pick_zone(V3 me, int want_type_lo, int want_type_hi, int *cur, DWORD *cur_t, DWORD now)
{
    if (want_type_lo >= 11) {
        int live = ob_live_hill();
        if (live >= 0) {
            if (live != *cur) {
                bot_log("[BOT] objectives: the live hill is at %.1f %.1f %.1f (%.0f away)\n", s_ob_z[live].c.x, s_ob_z[live].c.y, s_ob_z[live].c.z, dist3d(s_ob_z[live].c, me));
                *cur = live; *cur_t = now;
            }
            return live;
        }
    }
    static int score_at, in_since_ok;
    static DWORD in_t;
    int i, best = -1;
    float bs = 1e9f;
    int my_score = s_my_slot >= 0 ? s_score[s_my_slot] : -1;
    if (*cur >= 0) {
        ObZone *z = &s_ob_z[*cur];
        if (want_type_lo >= 11 && ob_inside(me, z)) {
            if (!in_t) { in_t = now; score_at = my_score; in_since_ok = 0; }
            if (my_score > score_at) { in_since_ok = 1; in_t = now; score_at = my_score; }
            else if (!in_since_ok && now - in_t > 5000 && now - s_hunted_t > 5000) {
                s_ob_bad_t[*cur] = now;
                bot_log("[BOT] objectives: %s at %.1f %.1f doesn't score: not the live one\n", z->type >= 11 ? "the hill" : "the territory", z->c.x, z->c.y);
                *cur = -1; in_t = 0;
            } else if (in_since_ok && now - in_t > 6000 && now - s_hunted_t > 5000) {   /* it stopped scoring: the hill moved */
                s_ob_bad_t[*cur] = now;
                bot_log("[BOT] objectives: the hill stopped scoring: it moved\n");
                *cur = -1; in_t = 0;
            }
        } else in_t = 0;
        if (*cur >= 0) return *cur;
    }
    for (i = 0; i < s_ob_nz; i++) {
        ObZone *z = &s_ob_z[i];
        float d, sc;
        if (z->type < want_type_lo || z->type > want_type_hi) continue;
        if (want_type_lo == 10 && s_tm_my >= 0 && s_tm_my < 8 && g_h2_terr_own[s_tm_my][i] && i != *cur) continue;   /* ours already */
        if (s_ob_bad_t[i] && now - s_ob_bad_t[i] < 25000) continue;
        d = dist3d(z->c, me);
        sc = d;
        if (want_type_lo == 10) {   /* territories: spread out, one bot a territory */
            int j;
            for (j = 0; j < TB_N; j++) {
                TBot *o = &g_h2_tboard.bot[j];
                if (j != BOT_PAD && o->on && o->team == s_tm_my && now - o->t < 2000 && dist2d(o->goal, z->c) < z->r) sc += 40.0f;
            }
            /* one its route map knows a way to first (2026-12-20 Land Grab on Midship: both blue bots spent the match
             * under a raised territory and at a gap in the floor, while red's lay on their own level) */
            if (s_nav_n > 20 && !nav_reachable(me, z->c, now)) sc += 30.0f;
        }
        if (sc < bs) { bs = sc; best = i; }
    }
    if (best < 0) { memset(s_ob_bad_t, 0, sizeof s_ob_bad_t); return -1; }
    *cur = best; *cur_t = now; in_t = 0;
    bot_log("[BOT] objectives: going to the %s at %.1f %.1f %.1f (%.0f away)\n", s_ob_z[best].type >= 11 ? "hill" : "territory",
            s_ob_z[best].c.x, s_ob_z[best].c.y, s_ob_z[best].c.z, dist3d(s_ob_z[best].c, me));
    return best;
}
/* under the objective with no known way up (2026-12-19 assault on Midship with a fresh map memory: bots stood under
 * the bomb's platform for 5 minutes): 4 s under it, then out 8 in one direction for 4 s and back for 6 s, a new
 * direction each time, until it is level with it. The way up it finds goes in the route map like any other walk. */
static V3 ob_reach(V3 me, V3 g, DWORD now)
{
    static DWORD under_t, cyc_t;
    static int searching, ang;
    static V3 last_g;
    if (ng_on()) return g;       /* it knows the way */
    if (dist2d(g, last_g) > 3.0f) { under_t = 0; searching = 0; last_g = g; }
    if (fabsf(g.z - me.z) < 1.0f) { under_t = 0; if (searching) bot_log("[BOT] objectives: found a way up\n"); searching = 0; return g; }
    if (!searching) {
        if (dist2d(me, g) < 4.0f && g.z - me.z > 1.2f) {
            if (!under_t) under_t = now;
            if (now - under_t > 4000) { searching = 1; cyc_t = now; ang = (int)(BOT_PAD * 2 + (now / 1000) % 6); bot_log("[BOT] objectives: it's above me (%.1f up) and I don't know the way: looking for one\n", g.z - me.z); }
        } else under_t = 0;
        return g;
    }
    if (now - cyc_t > 10000) { cyc_t = now; ang++; }
    if (now - cyc_t < 4000) { float a = ang * 1.0472f; return v3(g.x + cosf(a) * 8.0f, g.y + sinf(a) * 8.0f, me.z); }
    return g;
}
/* territories: who holds which. In one 10 s while the team's score went up (a held territory scores each second): it is
 * ours. An enemy known inside one of ours: lost. */
static int ob_team_score(void)
{
    int i, s = 0;
    for (i = 0; i < DM_P; i++) if (s_score[i] > 0 && tm_slot_team(i) == s_tm_my) s += s_score[i];
    return s;
}
static void ob_terr_watch(V3 me, int z, DWORD now)
{
    static DWORD in_t;
    static int in_z = -1, sc0;
    int i;
    if (s_tm_my < 0 || s_tm_my >= 8) return;
    for (i = 0; i < s_ob_nz; i++) {   /* lost: an enemy known inside in the last 3 s */
        int j;
        if (!g_h2_terr_own[s_tm_my][i]) continue;
        for (j = 0; j < DM_P; j++)
            if (s_dk[j].known_t && now - s_dk[j].known_t < 3000 && ob_enemy_slot(j) && ob_inside(s_dk[j].known, &s_ob_z[i])) {
                g_h2_terr_own[s_tm_my][i] = 0;
                bot_log("[BOT] objectives: %s is in our territory at %.1f %.1f: counting it lost\n", dm_name(j), s_ob_z[i].c.x, s_ob_z[i].c.y);
                break;
            }
    }
    if (!ob_inside(me, &s_ob_z[z])) { in_z = -1; return; }
    if (in_z != z) { in_z = z; in_t = now; sc0 = ob_team_score(); return; }
    if (now - in_t > 10000) {
        int sc = ob_team_score();
        if (sc > sc0 && !g_h2_terr_own[s_tm_my][z]) {
            g_h2_terr_own[s_tm_my][z] = now;
            bot_log("[BOT] objectives: the territory at %.1f %.1f is ours (team score %d -> %d)\n", s_ob_z[z].c.x, s_ob_z[z].c.y, sc0, sc);
        }
        in_t = now; sc0 = sc;
    }
}
/* carrying: 6 s without getting 1.5 nearer home or 4 away from where it was (a side route first goes round) is a route link it can't walk
 * (2026-12-20 Midship: the learned way up to the blue flag went through points left by jumps; carriers paced at the
 * ramp's foot 10-25 s, too busy to count as stuck, and died there): charge the link it is on and hop */
/* the option to use: the best average so far (the written rule starts at 2 good of 3, the others 1 of 2) plus a
 * bonus for options tried little, so a new idea gets its chance and a bad one is dropped */
static int obl_pick(int c)
{
    int a, best = s_obl_def[c].def, n = 0;
    float bs = -1;
    for (a = 0; a < s_obl_def[c].arms; a++) n += s_obl_ok[c][a] + s_obl_fail[c][a];
    for (a = 0; a < s_obl_def[c].arms; a++) {
        int t = s_obl_ok[c][a] + s_obl_fail[c][a];
        float po = a == s_obl_def[c].def ? 2.0f : 1.0f, pn = a == s_obl_def[c].def ? 3.0f : 2.0f;
        float sc = (s_obl_ok[c][a] + po) / (t + pn) + 0.45f * sqrtf(logf((float)n + 2.0f) / (t + 1.0f)) + (rand() % 100) * 0.0005f;
        if (sc > bs) { bs = sc; best = a; }
    }
    bot_log("[BOT] learn: %s: trying \"%s\" (%d good of %d on this map)\n", s_obl_def[c].key, s_obl_def[c].name[best],
            s_obl_ok[c][best], s_obl_ok[c][best] + s_obl_fail[c][best]);
    return best;
}
static void obl_result(int c, int a, int ok, const char *why)
{
    if (a < 0 || a >= s_obl_def[c].arms) return;
    if (!fight_learns()) return;
    if (ok) s_obl_ok[c][a]++; else s_obl_fail[c][a]++;
    s_mem_dirty = 1;
    bot_log("[BOT] learn: %s: \"%s\" %s (%s): now %d good of %d\n", s_obl_def[c].key, s_obl_def[c].name[a], ok ? "worked" : "failed",
            why, s_obl_ok[c][a], s_obl_ok[c][a] + s_obl_fail[c][a]);
}
static DWORD s_carry_best_t;
static void ob_carry_watch(V3 me, V3 g, DWORD now)
{
    static float best;
    static V3 last_g, at0;
    float d = dist3d(me, g);
    if (!s_carry_best_t || dist3d(g, last_g) > 3.0f || now - s_carry_best_t > 20000) { s_carry_best_t = now; best = d; last_g = g; at0 = me; return; }
    if (d < best - 1.5f || dist2d(me, at0) > 4.0f) { best = d < best ? d : best; s_carry_best_t = now; at0 = me; return; }   /* nearer, or on the way round */
    if (now - s_carry_best_t > 6000 && d > 3.0f) {
        bot_log("[BOT] objectives: carrying, 6 s and no nearer (%.1f away)%s\n", d,
                s_route_was && s_route_a >= 0 && s_route_b >= 0 ? ": the route link here doesn't work" : ": no route link to blame");
        if (s_route_was && s_route_a >= 0 && s_route_b >= 0) nav_edge_fail(s_route_a, s_route_b);
        s_route_n = 0;   /* plan again now */
        s_jump_until = now + 250;
        s_carry_best_t = now; best = d; at0 = me;
    }
}
/* on its way to an objective, nobody in view: 8 s in the same 4 metres and it isn't there: the link it is on doesn't
 * work, plan another way (2026-12-23: bots rocked between two points for whole matches; rocking is not "stuck") */
static void ob_go_watch(V3 me, V3 g, DWORD now)
{
    static DWORD t, last;
    static V3 at0;
    if (!t || now - last > 2000 || dist3d(me, at0) > 4.0f || dist3d(me, g) < 4.0f || now - s_visible_t < 1500) { t = last = now; at0 = me; return; }
    last = now;
    if (now - t < 8000) return;
    bot_log("[BOT] objectives: 8 s and still at %.1f %.1f %.1f (%.1f to go)%s\n", me.x, me.y, me.z, dist3d(me, g),
            s_route_was && s_route_a >= 0 && s_route_b >= 0 ? ": another way" : ": no route link to blame");
    if (s_route_was && s_route_a >= 0 && s_route_b >= 0) nav_edge_fail(s_route_a, s_route_b);
    s_route_n = 0;
    t = now - 4000;     /* still here in 4 s: the next one */
}
/* the objective's goal for this bot; 0: nothing to do for it now (slayer play) */
static int ob_goal(V3 me, DWORD now, V3 *g)
{
    static DWORD said;
    static int said_k;
    int k = 0, z;
    ObItem *it;
    const char *what = "";
    s_ob_hide = 0; s_ob_urgent = 0;
    if (!s_mp || s_ob_mode == OB_NONE) return 0;
    if (s_ob_mode == OB_CTF) {
        ObItem *mine = s_team ? ob_item(1, s_tm_my) : NULL, *theirs = NULL;
        int i, home = ob_point(0, s_tm_my);
        for (i = 0; i < s_ob_ni; i++) if (s_ob_it[i].kind == 1 && s_ob_it[i].team != s_tm_my) theirs = &s_ob_it[i];
        if (s_ob_carry == 1 && home >= 0 && mine && dist3d(mine->at, s_ob_z[home].c) > 2.5f && dist2d(me, s_ob_z[home].c) < 8.0f) {
            /* home with theirs while ours is out: it can't score until ours is back (2026-12-20: a red carrier stood
             * 12 s on its stand while blue carried red's flag, and died there): hide near by (dm_goal), teammates
             * go for ours */
            static DWORD said_hold;
            if (s_obl_home < 0) s_obl_home = obl_pick(OBL_HOME);   /* the rule (hide) first; learned per map */
            if (s_obl_home == 1) { *g = mine->at; k = 18; what = "home with their flag but ours is out: going after ours myself"; }
            else {
                if (now - said_hold > 10000) { said_hold = now; bot_log("[BOT] objectives: home with their flag but ours is out (at %.1f %.1f): hiding until it is back\n", mine->at.x, mine->at.y); }
                s_nav_carry = 0; s_carry_best_t = 0;
                return 0;
            }
        }
        else if (s_ob_carry == 1 && home >= 0) { *g = s_ob_z[home].c; k = 1; what = "bringing the flag home"; }
        else if (mine && home >= 0 && dist3d(mine->at, s_ob_z[home].c) > 2.5f &&
                 /* our flag is out: the defender and one more go after it, or anyone close to it; the rest keep
                  * attacking (2026-12-20 4v4: all four ran back for it and nobody ever pushed) */
                 (s_tm_mates < 2 || s_tm_role == TR_SLAYER || s_tm_rank == 3 || dist2d(mine->at, me) < (mine->slot >= 0 ? 12.0f : 18.0f) ||
                  /* a teammate has theirs: it can't score until ours is back, so everyone goes for ours */
                  (theirs && theirs->slot >= 0 && !ob_enemy_slot(theirs->slot)))) {
            *g = mine->at; k = 2; what = mine->slot >= 0 ? "after the one with our flag" : "returning our flag";
        } else if (theirs && theirs->slot >= 0 && !ob_enemy_slot(theirs->slot)) {   /* a teammate has theirs: escort */
            if (dist2d(theirs->at, me) > 4.0f) { *g = theirs->at; k = 3; what = "escorting our flag carrier"; }   /* close: 6 left carriers alone in the middle */
        } else if (theirs && (s_tm_role != TR_SLAYER || s_tm_mates < 2)) {   /* attack */
            *g = theirs->at; k = 4; what = "going for their flag";
            if (dist2d(theirs->at, me) < 1.2f && fabsf(theirs->at.z - me.z) < 1.5f && theirs->slot < 0) s_ob_x = now;
        } else if (home >= 0 && dist2d(s_ob_z[home].c, me) > 8.0f) { *g = s_ob_z[home].c; k = 5; what = "defending our flag"; }
    } else if (s_ob_mode == OB_BALL) {
        it = ob_item(2, -1);
        if (s_ob_carry == 2) {   /* hold it: a learned hold spot, else a hiding spot (few ways in) */
            int i, best = -1;
            float bs = 1e9f;
            for (i = 0; i < s_spot_n; i++) {
                Spot *sp = &s_spots[i];
                float d = dist2d(v3(sp->x, sp->y, 0), me), sc;
                if (sp->kind != SPOT_BALLHOLD || d > 40.0f || fabsf(sp->z - me.z) > 8.0f) continue;
                sc = d - 4.0f * sp->count;
                if (sc < bs) { bs = sc; best = i; }
            }
            if (best >= 0) { *g = v3(s_spots[best].x, s_spots[best].y, s_spots[best].z); k = 6; what = "holding the ball at a spot that worked"; }
            else s_ob_hide = 1;
        } else if (it && it->slot < 0) {
            *g = it->at; k = 7; what = "getting the ball";
            if (dist2d(it->at, me) < 1.2f && fabsf(it->at.z - me.z) < 1.5f) s_ob_x = now;
        } else if (it && !ob_enemy_slot(it->slot)) {
            if (dist2d(it->at, me) > 7.0f) { *g = it->at; k = 8; what = "guarding our ball carrier"; }
        } else if (it) { *g = it->at; k = 9; what = "after the ball carrier"; }
    } else if (s_ob_mode == OB_BOMB) {
        ObItem *mine = NULL, *theirs = NULL;
        int i, plant = -1, ours = ob_point(3, s_tm_my);
        for (i = 0; i < s_ob_nz; i++) if (s_ob_z[i].type == 3 && s_ob_z[i].team != s_tm_my) plant = i;
        for (i = 0; i < s_ob_ni; i++) if (s_ob_it[i].kind == 3) { if (s_ob_it[i].team == s_tm_my || s_ob_it[i].slot == s_my_slot) mine = &s_ob_it[i]; else theirs = &s_ob_it[i]; }
        {
            int planted = mine && mine->slot < 0 && plant >= 0 && dist2d(mine->at, s_ob_z[plant].c) < 1.5f && fabsf(mine->at.z - s_ob_z[plant].c.z) < 1.5f;
            if (!planted && s_obl_guard >= 0) { obl_result(OBL_GUARD, s_obl_guard, 1, "it went and I was alive"); s_obl_guard = -1; }
        }
        if (s_ob_carry == 3 && plant >= 0) {
            ObZone *pz = &s_ob_z[plant];
            /* on the plant spot: stand still while it arms (2026-12-20: the first carrier to get there was walked off it
             * by the stuck-spot steering and "backing up" within seconds) */
            /* the plant marker is a point (r 0): 0.9 off it for 30 s armed nothing (2026-12-20), so onto it first */
            if (dist2d(me, pz->c) < (pz->r * 0.8f > 0.4f ? pz->r * 0.8f : 0.4f) && fabsf(me.z - pz->c.z) < 1.2f) {
                static DWORD said_on;
                *g = me; k = 10; what = "on their plant spot, arming the bomb";
                s_obl_carry_ok = 1;
                if (now - said_on > 8000) { said_on = now; bot_log("[BOT] objectives: on their plant spot at %.1f %.1f %.1f (marker %.1f %.1f %.1f): holding still\n", me.x, me.y, me.z, pz->c.x, pz->c.y, pz->c.z); }
            } else if (dist2d(me, pz->c) < 3.0f && fabsf(me.z - pz->c.z) < 1.2f) {
                *g = pz->c; k = 10; what = "stepping onto their plant spot";   /* close: straight on, no route points */
                s_follow_route_until = 0;
            } else { *g = pz->c; k = 10; what = "taking the bomb to their base"; }
        }
        else if (theirs && theirs->slot >= 0 && ob_enemy_slot(theirs->slot)) { *g = theirs->at; k = 11; what = "after their bomb carrier"; }
        else if (mine && mine->slot >= 0 && !ob_enemy_slot(mine->slot)) {
            if (dist2d(mine->at, me) > 6.0f) { *g = mine->at; k = 12; what = "escorting our bomb carrier"; }
        } else if (mine && mine->slot < 0 && plant >= 0 && dist2d(mine->at, s_ob_z[plant].c) < 1.5f && fabsf(mine->at.z - s_ob_z[plant].c.z) < 1.5f) {
            /* planted on their spot: it goes off by itself (2026-12-20, the first plant: the team went back to pick it
             * up and two died in the blast). Guard it from 7 away */
            V3 pc = s_ob_z[plant].c;
            float dx = me.x - pc.x, dy = me.y - pc.y, dd = sqrtf(dx * dx + dy * dy);
            static const float gdist[3] = { 4.0f, 7.0f, 11.0f };   /* 7: the rule; learned per map */
            float gd;
            if (s_obl_guard < 0 && dd < 15.0f) s_obl_guard = obl_pick(OBL_GUARD);
            gd = gdist[s_obl_guard >= 0 ? s_obl_guard : 1];
            if (dd < gd - 1.0f) {
                if (dd < 0.3f) { dx = 1; dy = 0; dd = 1; }
                *g = v3(pc.x + dx / dd * gd, pc.y + dy / dd * gd, me.z); k = 17; what = "our bomb is planted: guarding it from outside the blast";
            }
        } else if (mine && mine->slot < 0 && (s_tm_role != TR_SLAYER || s_tm_mates < 2)) {
            *g = mine->at; k = 13; what = "getting our bomb";
            if (dist2d(mine->at, me) < 1.2f && fabsf(mine->at.z - me.z) < 1.5f) s_ob_x = now;
        } else if (ours >= 0 && dist2d(s_ob_z[ours].c, me) > 8.0f) { *g = s_ob_z[ours].c; k = 14; what = "guarding our base"; }
    } else if (s_ob_mode == OB_KING) {
        if ((z = ob_pick_zone(me, 11, 20, &s_ob_hill, &s_ob_hill_t, now)) >= 0) {
            ObZone *zz = &s_ob_z[z];
            *g = ob_inside(me, zz) && dist2d(me, zz->c) < zz->r * 0.6f ? me : ob_in(zz); k = 15; what = "taking the hill";
        }
    } else if (s_ob_mode == OB_TERR) {
        if ((z = ob_pick_zone(me, 10, 10, &s_ob_terr, &s_ob_terr_t, now)) >= 0) {
            ObZone *zz = &s_ob_z[z];
            static int pz = -1;
            static float pbest;
            static DWORD pt;
            float d = dist3d(me, zz->c);
            *g = ob_inside(me, zz) ? me : zz->c; k = 16; what = "taking a territory";
            ob_terr_watch(me, z, now);
            /* no closer in 15 s (not inside, not under fire): it can't get there from here; another one */
            if (z != pz || d > pbest + 8.0f) { pz = z; pbest = d; pt = now; }   /* a new one, or respawned far off */
            else if (ob_inside(me, zz) || d < pbest - 1.0f) { if (d < pbest) pbest = d; pt = now; }
            if (z == pz && now - pt > 15000 && now - s_hunted_t > 5000) {
                bot_log("[BOT] objectives: 15 s and no closer to the territory at %.1f %.1f %.1f (%.0f away): trying another\n", zz->c.x, zz->c.y, zz->c.z, d);
                s_ob_bad_t[z] = now; s_ob_terr = -1; pz = -1;
            } else if (s_tm_my >= 0 && s_tm_my < 8 && g_h2_terr_own[s_tm_my][z] && ob_inside(me, zz) && now - g_h2_terr_own[s_tm_my][z] > 3000) {
                s_ob_bad_t[z] = now - 15000; s_ob_terr = -1;   /* taken: on to one we don't hold */
            } else if (ob_inside(me, zz) && now - s_ob_terr_t > 45000) { s_ob_bad_t[z] = now; s_ob_terr = -1; }   /* not taking: leave it */
        }
    }
    /* 2026-12-19 first objective test: fights pulled every bot off the objective (it went to the goal only with no
     * enemy in view); carrying, taking it, or a hill: the objective first, shooting on the way */
    s_nav_carry = k == 1 || k == 10;
    if (k == 1 || k == 10) ob_carry_watch(me, *g, now); else s_carry_best_t = 0;
    if (k == 2 || k == 4 || k == 5 || k == 6 || k == 7) ob_go_watch(me, *g, now);
    s_ob_urgent = k == 17 || k == 18 || k == 1 || k == 2 || k == 4 || k == 6 || k == 7 || k == 10 || k == 13 || k == 15 || k == 16 || (s_ob_hide && s_ob_carry);
    if (k) {
        *g = ob_reach(me, *g, now);
        s_tm_goal = *g; s_tm_act = TA_OBJ;
        if (k != said_k && now - said > 3000) { said = now; bot_log("[BOT] objectives: %s (%.0f away)\n", what, dist2d(*g, me)); }
    }
    said_k = k;
    return k != 0;
}
/* fire priority: whoever carries something of ours, or the ball, or stands in our hill */
static float ob_bonus(int sl)
{
    int i;
    if (s_ob_mode == OB_NONE || !ob_enemy_slot(sl)) return 0;
    for (i = 0; i < s_ob_ni; i++) if (s_ob_it[i].slot == sl) return 12.0f;
    if ((s_ob_mode == OB_KING || s_ob_mode == OB_TERR) && (s_ob_hill >= 0 || s_ob_terr >= 0)) {
        uint32_t o = tm_slot_obj(sl);
        if (o && ob_inside(tm_obj_at(o), &s_ob_z[s_ob_mode == OB_KING ? s_ob_hill : s_ob_terr])) return 8.0f;
    }
    return 0;
}
/* learning: where it held the ball 10 s or more */
static void ob_learn(V3 me, DWORD now)
{
    static DWORD t0;
    static V3 at0;
    if (s_ob_carry != 2) { t0 = 0; return; }
    if (!t0 || dist2d(me, at0) > 6.0f) { t0 = now; at0 = me; return; }
    if (now - t0 > 10000) { mem_spot(SPOT_BALLHOLD, at0); bot_log("[BOT] objectives: held the ball 10 s at %.1f %.1f: a hold spot\n", at0.x, at0.y); t0 = now; }
}

static int dm_goal(V3 me, DWORD now, V3 *g)
{
    static DWORD said;
    int i, j;
    s_tm_act = TA_ROAM;
    if (ob_goal(me, now, g)) return 1;
    if (s_ob_carry) s_ob_hide = 1;   /* carrying it with nowhere to go: hide, never chase weapons */
    if (!s_tm_last && !s_ob_carry && dm_power_goal(me, now, g)) { s_tm_act = TA_POWER; s_tm_goal = *g; return 1; }
    if (!s_tm_last && !s_ob_carry && dm_weapon_goal(me, now, g)) { s_tm_act = TA_WEAPON; s_tm_goal = *g; return 1; }
    if (!s_tm_last && !s_ob_hide && tm_goal(me, now, g)) return 1;
    if (s_dm_strat == DM_LEADER || s_tm_last || s_ob_hide) {
        s_tm_act = TA_HIDE;
        int hunted = now - s_hunted_t < 3000;
        static int recent[4], ri;
        static int bad[8], bi;
        /* 2026-12-07 auto144: Rook never got to a hiding spot (no route there, stuck on the way): not reached in 25 s, the
         * spot is dropped for the match; only spots its route map plans to, away from learned stuck spots */
        if (s_hide >= 0 && now - s_hide_t > 25000 && dist2d(me, v3(s_nav[s_hide].x, s_nav[s_hide].y, 0)) > 2.5f) {
            bot_log("[BOT] slayer: hiding spot %.1f %.1f not reached in 25 s: another one\n", s_nav[s_hide].x, s_nav[s_hide].y);
            bad[bi++ & 7] = s_hide + 1; s_hide = -1;
        }
        static DWORD chk_t;
        if ((s_hide < 0 || (hunted && now - s_hide_t > 10000)) && now - chk_t > 1000) {   /* stays 10 s at least; never back to the last 4 spots */
            int q, tries;
            chk_t = now;   /* route checks: once a second at most */
            for (tries = 0; tries < 6; tries++) {
                int best = -1;
                float bs = -1e9f;
                for (i = 0; i < s_nav_n; i++) {
                    V3 p = v3(s_nav[i].x, s_nav[i].y, s_nav[i].z);
                    float d = dist2d(p, me), sc;
                    if (d > 35.0f || (hunted && d < 10.0f) || s_nav[i].n > 2 || fabsf(p.z - me.z) > 6.0f) continue;   /* few ways in: a wall */
                    for (q = 0; q < 4; q++) if (recent[q] == i + 1 && i != s_hide) break;
                    if (q < 4) continue;
                    for (q = 0; q < 8; q++) if (bad[q] == i + 1) break;
                    if (q < 8) continue;
                    sc = -d * 0.3f;
                    for (j = 0; j < DM_P; j++)
                        if (s_dk[j].known_t && now - s_dk[j].known_t < 20000) { float de = dist2d(p, s_dk[j].known); sc += de < 30.0f ? de : 30.0f; }
                    for (j = 0; j < s_spot_n; j++) {
                        float ds = dist2d(v3(s_spots[j].x, s_spots[j].y, 0), v3(p.x, p.y, 0));
                        if (s_spots[j].kind == SPOT_ENEMY && ds < 6.0f) sc -= 2.0f * s_spots[j].count;
                        if (s_spots[j].kind == SPOT_STUCK && ds < 3.0f && fabsf(s_spots[j].z - p.z) < 2.0f) sc -= 4.0f * s_spots[j].count;
                    }
                    if (sc > bs) { bs = sc; best = i; }
                }
                if (best < 0) break;
                if (best == s_hide || nav_reachable(me, v3(s_nav[best].x, s_nav[best].y, s_nav[best].z), now)) {
                    if (best != s_hide) {
                        bot_log("[BOT] slayer: %s: hiding spot %.1f %.1f %.1f (%.0f away, few ways in)\n", hunted ? "hunted: moving" : "I lead",
                                s_nav[best].x, s_nav[best].y, s_nav[best].z, dist2d(v3(s_nav[best].x, s_nav[best].y, 0), me));
                        s_hide = best;
                        recent[ri++ & 3] = best + 1;
                        s_hide_t = now;
                    }
                    break;
                }
                bad[bi++ & 7] = best + 1;   /* no route there */
            }
        }
        if (s_hide < 0) return 0;
        *g = v3(s_nav[s_hide].x, s_nav[s_hide].y, s_nav[s_hide].z);
        s_tm_goal = *g;
        return 1;
    }
    s_hide = -1;
    if (s_dm_strat == DM_HUNT && s_lead_slot >= 0 && s_lead_slot < DM_P) {   /* the leader's last known place */
        DmKnow *k = &s_dk[s_lead_slot];
        if (k->known_t && k->went_t != k->known_t && now - k->known_t < 30000) {
            if (dist2d(k->known, me) < 4.0f) { k->went_t = k->known_t; if (now - said > 8000) { said = now; bot_log("[BOT] slayer: %s isn't where I last knew them\n", dm_name(s_lead_slot)); } }
            else {
                if (now - said > 8000) { said = now; bot_log("[BOT] slayer: hunting %s: going where they were %s %.0f s ago (%.0f away)\n", dm_name(s_lead_slot),
                                                              dm_src(k->src), (now - k->known_t) / 1000.0f, dist2d(k->known, me)); }
                *g = k->known; s_tm_act = TA_HUNT; s_tm_goal = *g;
                return 1;
            }
        }
    }
    {   /* a fight seen or heard in the last 15 s */
        int bj = -1;
        for (j = 0; j < DM_P; j++) {
            DmKnow *k = &s_dk[j];
            if (!k->known_t || k->went_t == k->known_t || now - k->known_t > 15000) continue;
            if (s_dm_strat == DM_PICK && j == s_lead_slot) continue;
            if (s_team && s_tm_state == TS_AHEAD && dist2d(k->known, me) > 35.0f) continue;   /* ahead: no chasing across the map */
            if (bj < 0 || k->known_t > s_dk[bj].known_t) bj = j;
        }
        if (bj >= 0) {
            DmKnow *k = &s_dk[bj];
            if (dist2d(k->known, me) < 4.0f) k->went_t = k->known_t;
            else {
                if (now - said > 8000) { said = now; bot_log("[BOT] slayer: going to where %s was %s %.0f s ago (%.0f away)\n", dm_name(bj),
                                                              dm_src(k->src), (now - k->known_t) / 1000.0f, dist2d(k->known, me)); }
                *g = k->known;
                return 1;
            }
        }
    }
    /* hot spots */
    if (s_hot >= 0 && s_hot < s_spot_n && (dist2d(v3(s_spots[s_hot].x, s_spots[s_hot].y, 0), me) < 4.0f || now - s_hot_t > 40000)) {
        s_hot_done[s_hot_i++ & 7] = s_hot + 1; s_hot = -1;
    }
    if (s_hot < 0) {
        int tot = 0, pick;
        for (j = 0; j < s_spot_n; j++) {
            Spot *sp = &s_spots[j];
            float d = dist2d(v3(sp->x, sp->y, 0), me);
            int done = 0, q;
            if (!hot_w(sp) || d < 8.0f || fabsf(sp->z - me.z) > 8.0f) continue;
            if (s_dm_strat == DM_TIGHT && d > 45.0f) continue;   /* tight: don't run across the map */
            for (q = 0; q < 8; q++) if (s_hot_done[q] == j + 1) done = 1;
            if (done || nav_find(v3(sp->x, sp->y, sp->z), 4.0f, 2.0f) < 0) continue;
            tot += hot_w(sp);
        }
        if (tot > 0) {
            pick = rand() % tot;
            for (j = 0; j < s_spot_n; j++) {
                Spot *sp = &s_spots[j];
                float d = dist2d(v3(sp->x, sp->y, 0), me);
                int done = 0, q;
                if (!hot_w(sp) || d < 8.0f || fabsf(sp->z - me.z) > 8.0f) continue;
                if (s_dm_strat == DM_TIGHT && d > 45.0f) continue;
                for (q = 0; q < 8; q++) if (s_hot_done[q] == j + 1) done = 1;
                if (done || nav_find(v3(sp->x, sp->y, sp->z), 4.0f, 2.0f) < 0) continue;
                if ((pick -= hot_w(sp)) < 0) { s_hot = j; s_hot_t = now; break; }
            }
            if (s_hot >= 0)
                bot_log("[BOT] slayer: nobody seen or heard: checking a hot spot %.1f %.1f (enemies seen there %d times, %.0f away)\n",
                        s_spots[s_hot].x, s_spots[s_hot].y, s_spots[s_hot].count, dist2d(v3(s_spots[s_hot].x, s_spots[s_hot].y, 0), me));
        }
    }
    if (s_hot >= 0) { *g = v3(s_spots[s_hot].x, s_spots[s_hot].y, s_spots[s_hot].z); return 1; }
    return 0;
}

/* route-map lead (2026-12-06): past the known way, head for the learned point farthest from the level start that the
 * route map reaches from here (40 runs of Outskirts walked it far past the Hunter door), along the route map. A goal
 * that brings no progress for 45 s is dropped. */
static int s_far_goal = -1, s_cap_route;
static DWORD s_far_t, s_far_prog_t;
static float s_far_best;
static uint8_t s_far_done[NAV_MAX];
static int nav_far(V3 me, V3 start)
{
    static int16_t q[NAV_MAX];
    static uint8_t seen[NAV_MAX];
    int a = nav_find(me, 3.0f, 1.5f), qh = 0, qt = 0, best = -1, i, k;
    float bd = dist2d(me, start) + 10.0f;
    if (a < 0) return -1;
    memset(seen, 0, sizeof seen);
    q[qt++] = (int16_t)a; seen[a] = 1;
    while (qh < qt) {
        int c = q[qh++];
        NavNode *nd = &s_nav[c];
        float d = dist2d(v3(nd->x, nd->y, 0), v3(start.x, start.y, 0));
        if (!s_far_done[c] && d > bd && d < 700.0f && (fabsf(nd->x) > 1.0f || fabsf(nd->y) > 1.0f)) { bd = d; best = c; }
        for (k = 0; k < nd->n; k++) {
            int nb = nd->nb[k];
            if (nb < 0 || nb >= s_nav_n || seen[nb] || nd->fail[k] >= 3) continue;
            seen[nb] = 1; q[qt++] = (int16_t)nb;
        }
    }
    (void)i;
    return best;
}
static int s_route_pt = -1;              /* the way-forward point it got stuck going to: keeps to the route map for it */
static DWORD s_ctl_hold_t;               /* lift switch: when X went down (0: not holding) */
static DWORD s_lift_t;                   /* lift switch: last time it was walking to / waiting at one */
static int s_cap_i = -1;                 /* the next way-forward point */
static DWORD s_cap_far_chk;
static DWORD s_cap_t, s_cap_said, s_cap_wait_t, s_cap_front_t, s_cap_in_t;
static DWORD s_their_path_until;   /* lead: going the other player's way (their trail) until then */
static int s_skip_run;             /* lead: way-forward points skipped in a row (none reached between) */
static int s_cap_front_n = -1, s_cap_turn, s_cap_waiting, s_cap_exploring;
static uint32_t s_cap_veh = NONE_IDX;

static void cap_reset(void) { s_cap_i = -1; s_cap_front_n = -1; s_cap_turn = 0; s_cap_waiting = 0; s_cap_exploring = 0; }

#include "h2_fly.inc"
#include "h2_story.inc"
/* the place to head for now; *drive: that stretch was driven (get a vehicle) */
static int cap_goal(V3 me, int in_veh, int fighting, DWORD now, V3 *g, int *drive)
{
    int j, hi;
    float reach = in_veh ? 6.0f : 2.5f;
    *drive = 0;
    if (!s_mem_map[0]) return 0;
    {   /* put somewhere else at once (a checkpoint revert, a respawn): pick its place on the way forward again. auto111
         * on The Arbiter: after both died it kept heading for point 20 from back below the walkway (point 12) */
        static V3 last;
        static DWORD last_t;
        /* no time limit: while dead this isn't called (auto112 missed a respawn 7 s later); a false alarm only
         * re-picks the nearest point */
        if (last_t && !in_veh && s_cap_i >= 0 && dist3d(me, last) > 8.0f) {
            bot_log("[BOT] lead: moved %.0f at once (a revert or a respawn): finding my place on the way forward again (was point %d)\n",
                    dist3d(me, last), s_cap_i);
            cap_reset();
        }
        last = me; last_t = now;
    }
    if (s_solo && ng_on() && story_goal(me, fighting, now, g)) { s_cap_route = 1; return 1; }
    if (s_cap_i < 0 || s_cap_i > s_prog_n) {
        j = s_prog_n ? prog_near(me, 0, s_prog_n - 1, 40.0f, 2.5f) : -1;   /* on its own level first */
        if (j < 0 && s_prog_n) j = prog_near(me, 0, s_prog_n - 1, 40.0f, 8.0f);
        s_cap_i = j >= 0 ? j + 1 : 0;
        s_cap_t = now;
        bot_log("[BOT] lead: starting from way-forward point %d of %d on %s\n", s_cap_i, s_prog_n, s_mem_map);
    }
    /* auto100 (2026-12-06 Outskirts): a way-forward list rebuilt from wandering stays near the start and kept leading
     * both bots back there; when the route map reaches 40+ farther from the start than any list point, follow it */
    if (s_cap_i < s_prog_n && s_mem_on && s_nav_n > 50 && now - s_cap_far_chk > 30000) {
        V3 st = prog_v(0);
        float pf = 0, fd;
        int f;
        s_cap_far_chk = now;
        for (j = 0; j < s_prog_n; j++) { float d = dist2d(prog_v(j), st); if (d > pf) pf = d; }
        f = nav_far(me, st);
        fd = f >= 0 ? dist2d(v3(s_nav[f].x, s_nav[f].y, 0), st) : 0;
        if (f >= 0 && fd > pf + 40.0f) {
            bot_log("[BOT] lead: the way forward only reaches %.0f from the start, the route map %.0f: following the route map\n", pf, fd);
            s_cap_i = s_prog_n;
        }
    }
    /* passed: the farthest of the next 12 points within reach (the ones before it were a detour) */
    hi = s_cap_i + 12 < s_prog_n - 1 ? s_cap_i + 12 : s_prog_n - 1;
    for (j = hi; j >= s_cap_i; j--)
        /* height within 1.0 (was 3.0: on The Arbiter the ledge points, 1.5 up, counted as passed from the floor
         * under them, so it never took the side ramp and walked into the wall, 2026-12-07) */
        /* ...and no more than 0.6 above it: by the end wall the floor rises to 70.5, and the ledge points (71.5)
         * still counted as passed from under them (2026-12-07, both bots pinned at 112.2 -1.8 for 15 minutes) */
        if (dist2d(me, prog_v(j)) < reach && s_prog[j].z - me.z < 0.6f && me.z - s_prog[j].z < 1.0f) {
            int k;
            for (k = s_cap_i; k < j; k++) if (s_prog[k].skip < 60000) s_prog[k].skip++;
            if (s_prog[j].ok < 60000) s_prog[j].ok++;
            s_run_led += j - s_cap_i + 1;
            s_cap_i = j + 1; s_cap_t = now; s_mem_dirty = 1; s_skip_run = 0;
            break;
        }
    /* a cutscene or a teleport put it farther on: carry on from there */
    if (s_cap_i < s_prog_n && dist3d(me, prog_v(s_cap_i)) > 40.0f) {
        j = prog_near(me, s_cap_i, s_prog_n - 1, 15.0f, 5.0f);
        if (j >= 0) { bot_log("[BOT] lead: moved on to point %d (from %d)\n", j + 1, s_cap_i); s_cap_i = j + 1; s_cap_t = now; }
    }
    if (s_cap_i < s_prog_n) {
        /* a fight pauses the give-up clock, but not while it keeps getting stuck on the way there (2026-12-06:
         * Outskirts point 8 behind a wall at -582 -620, stuck 20 times while grunts behind cover kept it 'fighting') */
        if (fighting && now - s_lead_blocked_t > 3000) s_cap_t = now;
        else if (now - s_lift_t < 2000) s_cap_t = now;   /* at a lift switch or riding: not lost */
        else if (now - s_guide_t < 2000) s_cap_t = now;  /* following a friendly AI that knows the way */
        else if (now - s_cap_t > (in_veh ? 20000u : 25000u)) {
            if (s_prog[s_cap_i].fail < 60000) s_prog[s_cap_i].fail++;
            s_run_lead_fails++; s_mem_dirty = 1;
            bot_log("[BOT] lead: could not reach way-forward point %d (%.1f %.1f %.1f) in %d s: skipping it\n", s_cap_i,
                    s_prog[s_cap_i].x, s_prog[s_cap_i].y, s_prog[s_cap_i].z, in_veh ? 20 : 25);
            /* the point is over its head (a ledge above the floor it stands on): the way up is behind it. Go back
             * to the last point at its own height before this one and climb from there (at most 3 times for one
             * point, then on as before) */
            if (s_prog[s_cap_i].z - me.z > 0.6f && dist2d(me, prog_v(s_cap_i)) < 8.0f) {
                static int under_pt = -1, under_n;
                int back = prog_near(me, s_cap_i > 12 ? s_cap_i - 12 : 0, s_cap_i - 1, 12.0f, 0.6f);
                if (under_pt != s_cap_i) { under_pt = s_cap_i; under_n = 0; }
                if (back >= 0 && under_n < 3) {
                    under_n++;
                    bot_log("[BOT] lead: point %d is %.1f over my head: going back to point %d (%.1f %.1f %.1f) to climb up from there (%d of 3)\n",
                            s_cap_i, s_prog[s_cap_i].z - me.z, back, s_prog[back].x, s_prog[back].y, s_prog[back].z, under_n);
                    s_cap_i = back; s_cap_t = now; s_skip_run = 0;
                    goto cap_skipped;
                }
            }
            s_cap_i++; s_cap_t = now;
            /* three skips in a row without reaching one: it is off the way (2026-12-07 The Arbiter: it skipped the side
             * ramp's points and then everything after them while walking into the wall). Go back to the nearest point
             * at its own height and retrace the way from there. */
            if (++s_skip_run >= 3) {
                int back = prog_near(me, 0, s_prog_n - 1, 8.0f, 1.0f);
                s_skip_run = 0;
                if (back >= 0 && back < s_cap_i - 1) {
                    bot_log("[BOT] lead: 3 points skipped in a row: going back to point %d (%.1f %.1f %.1f, my height) to retrace the way\n",
                            back, s_prog[back].x, s_prog[back].y, s_prog[back].z);
                    s_cap_i = back;
                }
            }
        cap_skipped:;
        }
    }
    if (s_cap_i < s_prog_n) {
        *g = prog_v(s_cap_i);
        for (j = s_cap_i; j < s_cap_i + 4 && j < s_prog_n; j++) if (s_prog[j].veh == 1) *drive = 1;
        if (now - s_cap_said > 10000) {
            s_cap_said = now;
            bot_log("[BOT] lead: heading for point %d of %d (%.1f away%s)\n", s_cap_i, s_prog_n, dist3d(me, *g), *drive ? ", driven" : "");
        }
        s_cap_exploring = 0;
        return 1;
    }
    /* past everything known: explore. The list grows as the bot moves (prog_track on itself). */
    {
        V3 a, b;
        float h, off;
        int k;
        if (!s_cap_exploring) {
            s_cap_exploring = 1; s_cap_front_n = s_prog_n; s_cap_front_t = now; s_cap_turn = 0;
            bot_log("[BOT] lead: past the known way on %s (%d points): exploring\n", s_mem_map, s_prog_n);
        }
        if (fighting) s_cap_front_t = now;
        if (s_prog_n != s_cap_front_n) {
            if (s_cap_turn) bot_log("[BOT] lead: new ground on heading %d: keeping it\n", s_cap_turn);
            s_cap_front_n = s_prog_n; s_cap_front_t = now;
        } else if (now - s_cap_front_t > 20000 || (now - s_lead_blocked_t < 1500 && now - s_cap_front_t > 6000)) {
            /* 2026-12-05 Outskirts: an opening ahead (no floor) stopped it on heading 0 for minutes: blocked, it
             * turns after 6 s */
            int blocked = now - s_cap_front_t <= 20000;
            s_cap_turn = s_cap_turn >= 8 ? 0 : s_cap_turn + 1;
            s_cap_front_t = now;
            bot_log("[BOT] lead: %s: trying heading %d\n", blocked ? "blocked (an opening or stuck) for 6 s" : "no new ground in 20 s", s_cap_turn);
        }
        if (s_prog_n >= 2) {
            a = prog_v(s_prog_n - 1);
            b = prog_v(s_prog_n - 6 > 0 ? s_prog_n - 6 : 0);
            h = atan2f(a.y - b.y, a.x - b.x);
        } else { a = me; h = 0; }
        if (SET(S_GOAL) != 0) h = atan2f(SET(S_GOALY) - a.y, SET(S_GOALX) - a.x);   /* told where the level goes */
        s_cap_route = 0;
        if (s_mp && (!fighting || s_ob_urgent) && dm_goal(me, now, g)) { *drive = 0; s_cap_route = 1; s_cap_front_t = now; return 1; }
        if (s_mem_on && s_nav_n > 50) {
            V3 start = s_prog_n ? prog_v(0) : me;
            if (fighting) s_far_prog_t = now;   /* a fight keeps the goal (auto100: the heading fallback pointed back at the start) */
            if (s_far_goal >= 0) {
                V3 fg = v3(s_nav[s_far_goal].x, s_nav[s_far_goal].y, s_nav[s_far_goal].z);
                float d = dist2d(fg, me);
                if (d < 3.0f || now - s_far_prog_t > 45000) {
                    bot_log("[BOT] lead: route-map goal %.1f %.1f %s\n", fg.x, fg.y, d < 3.0f ? "reached" : "no closer in 45 s: dropping it");
                    {   /* the whole spot, not just the node (its neighbours would be picked next) */
                        int k;
                        for (k = 0; k < s_nav_n; k++)
                            if (dist2d(v3(s_nav[k].x, s_nav[k].y, 0), v3(fg.x, fg.y, 0)) < 10.0f) s_far_done[k] = 1;
                    }
                    s_far_goal = -1;
                } else if (d < s_far_best - 2.0f) { s_far_best = d; s_far_prog_t = now; }
            }
            if (!fighting && (s_far_goal < 0 || now - s_far_t > 30000)) {
                int was = s_far_goal;
                s_far_goal = nav_far(me, start); s_far_t = now;
                if (s_far_goal < 0 && s_mp) {   /* deathmatch: every far spot visited: the round starts over */
                    memset(s_far_done, 0, sizeof s_far_done);
                    s_far_goal = nav_far(me, start);
                }
                if (s_far_goal >= 0 && s_far_goal != was) {
                    s_far_best = dist2d(v3(s_nav[s_far_goal].x, s_nav[s_far_goal].y, 0), me); s_far_prog_t = now;
                    bot_log("[BOT] lead: route map reaches %.1f %.1f (%.0f from the start, %.0f from here): going there\n",
                            s_nav[s_far_goal].x, s_nav[s_far_goal].y, dist2d(v3(s_nav[s_far_goal].x, s_nav[s_far_goal].y, 0), start), s_far_best);
                    if (!nav_reachable(me, v3(s_nav[s_far_goal].x, s_nav[s_far_goal].y, s_nav[s_far_goal].z), now))
                        bot_log("[BOT] lead: ...but no learned path from here plans to it (start node %d)\n", nav_find(me, 3.0f, 1.5f));
                }
            }
            if (s_far_goal >= 0) {   /* before enemy entrances: those can be back at the start */
                *g = v3(s_nav[s_far_goal].x, s_nav[s_far_goal].y, s_nav[s_far_goal].z);
                *drive = in_veh;
                s_cap_route = 1;
                s_cap_front_t = now;
                return 1;
            }
        }
        if (!fighting && entr_goal(me, now, g)) {
            *drive = in_veh;
            if (now - s_cap_said > 10000) {
                s_cap_said = now;
                bot_log("[BOT] lead: exploring toward where enemies came from (%.1f %.1f, %.1f to go)\n", g->x, g->y, dist2d(me, *g));
            }
            s_cap_front_t = now;
            return 1;
        }
        k = s_cap_turn;
        off = ((k + 1) / 2) * 0.7f * ((k & 1) ? 1.0f : -1.0f);
        g->x = a.x + cosf(h + off) * 15.0f; g->y = a.y + sinf(h + off) * 15.0f; g->z = a.z;
        *drive = in_veh || (s_prog_n && s_prog[s_prog_n - 1].veh == 1);
        if (now - s_cap_said > 10000) {
            s_cap_said = now;
            bot_log("[BOT] lead: exploring, heading %d, %.1f to go (way forward %d points)\n", s_cap_turn, dist2d(me, *g), s_prog_n);
        }
        return 1;
    }
}

/* ---- memory between the two bots: each save goes to the other PC (TCP 3082, data\bot_send.txt's address), which
 * keeps it as data\bot_memory\peer\<map>.txt and merges it into its own: route points and links, spots, vehicle
 * sides, and the way forward (the farther one wins; counts are the larger of the two, so merging twice changes
 * nothing). ---- */
#define MEM_PORT 3082
#define MEM_MAGIC 0x4D423248u   /* "H2BM" */
static volatile LONG s_peer_ready;
static char s_peer_map[64];
typedef struct { char map[64]; char *buf; int n; } MemSend;

/* data\bot_send.txt lists the other bot machines, separated by spaces or
   lines; peer_addr(n) resolves the n-th one (0 = none left) */
static int peer_addr(int n, struct sockaddr_in *to)
{
    char p[MAX_PATH], host[128] = "";
    FILE *f;
    int i;
    struct addrinfo hints, *res = NULL;
    bot_path(p, sizeof p, "bot_send.txt");
    if (!(f = fopen(p, "r"))) return 0;
    for (i = 0; i <= n; i++)
        if (fscanf(f, "%127s", host) != 1) { host[0] = 0; break; }
    fclose(f);
    if (!host[0]) return 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return 0;
    memset(to, 0, sizeof *to);
    to->sin_family = AF_INET; to->sin_port = htons(MEM_PORT);
    to->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 1;
}
static DWORD WINAPI mem_send_thread(LPVOID arg)
{
    MemSend *m = (MemSend *)arg;
    struct sockaddr_in to;
    SOCKET s;
    int i;
    for (i = 0; i < 16 && peer_addr(i, &to); i++) {
        int ok = 0;
        if ((s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) != INVALID_SOCKET) {
            uint32_t head[2] = { MEM_MAGIC, (uint32_t)m->n };
            if (!connect(s, (struct sockaddr *)&to, sizeof to))
                ok = send(s, (const char *)head, 8, 0) == 8 && send(s, m->map, 64, 0) == 64 && send(s, m->buf, m->n, 0) == m->n;
            shutdown(s, SD_SEND); closesocket(s);
        }
        {
            static int said;
            if (!ok && said++ < 5) bot_log("[BOT] memory: could not send %s to bot machine %d in data\\bot_send.txt\n", m->map, i + 1);
        }
    }
    free(m->buf); free(m);
    return 0;
}
static void mem_send(const char *map, const char *path)
{
    FILE *f = fopen(path, "rb");
    MemSend *m;
    long n;
    if (!f) return;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    m = (MemSend *)calloc(1, sizeof *m);
    if (!m || n <= 0 || n > (8 << 20) || !(m->buf = (char *)malloc((size_t)n))) { fclose(f); free(m); return; }
    m->n = (int)fread(m->buf, 1, (size_t)n, f);
    fclose(f);
    snprintf(m->map, sizeof m->map, "%s", map);
    CloseHandle(CreateThread(NULL, 0, mem_send_thread, m, 0, NULL));
}
static void peer_file(char *out, size_t n, const char *map)
{
    char dir[MAX_PATH];
    bot_path(dir, sizeof dir, "bot_memory");
    CreateDirectoryA(dir, NULL);
    bot_path(dir, sizeof dir, "bot_memory\\peer");
    CreateDirectoryA(dir, NULL);
    snprintf(out, n, "%s\\%s.txt", dir, map);
}
static DWORD WINAPI mem_recv_thread(LPVOID arg)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    BOOL yes = TRUE;
    (void)arg;
    if (l == INVALID_SOCKET) return 0;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(MEM_PORT); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 2)) { closesocket(l); return 0; }
    for (;;) {
        SOCKET c = accept(l, NULL, NULL);
        uint32_t head[2];
        char map[64], *buf = NULL;
        int got = 0, i, okname = 1;
        if (c == INVALID_SOCKET) { Sleep(200); continue; }
        if (recv(c, (char *)head, 8, MSG_WAITALL) == 8 && head[0] == MEM_MAGIC && head[1] > 0 && head[1] < (8u << 20) &&
            recv(c, map, 64, MSG_WAITALL) == 64 && (buf = (char *)malloc(head[1])) != NULL)
            got = recv(c, buf, (int)head[1], MSG_WAITALL) == (int)head[1];
        closesocket(c);
        map[63] = 0;
        for (i = 0; map[i]; i++) if (!isalnum((unsigned char)map[i]) && map[i] != '_') okname = 0;
        if (got && okname && map[0]) {
            char p[MAX_PATH];
            FILE *f;
            peer_file(p, sizeof p, map);
            if ((f = fopen(p, "wb")) != NULL) {
                fwrite(buf, 1, head[1], f); fclose(f);
                snprintf(s_peer_map, sizeof s_peer_map, "%s", map);
                InterlockedExchange(&s_peer_ready, 1);
            }
        }
        free(buf);
    }
}

/* ---- the bot hub (personal test setup, user 2026-12-15; tools/bot-hub, Docker on Tower): data\bot_hub.txt (or
 * H2_BOT_HUB) lists the hub's addresses, tried in that order with a 2 s connect each (the LAN address first, then
 * its Tailscale address for laptops and tablets away from home; "host" or "host:port", port 3090 by default).
 * Every save also goes there (a map's memory, _fight, _rivals, _challenge), and at each map start (and the melee
 * file at the first fight) the bot pulls every other machine's latest copy and merges it. No file: no hub. Releases
 * never ship the file. Player 1's bot (pad 0) does the network side for all the bots on the machine. ---- */
#define HUB_PORT 3090
#define HUB_PUSH 0x50483248u   /* "H2HP" */
#define HUB_PULL 0x51483248u   /* "H2HQ" */
#define HUB_SLOTS 4
#define HUB_MAXF 48
typedef struct { volatile LONG state; char name[64]; int n; } HubSlot;   /* state 0 free, 1 pulling, 2 ready */
static HubSlot s_hub[HUB_SLOTS];
static volatile LONG s_hub_good = -1;   /* the address that answered last */
static void fight_merge(const char *path);

static int hub_line(int n, char *host, size_t hn)
{
    char p[MAX_PATH], w[128];
    const char *env = getenv("H2_BOT_HUB");
    int i = 0;
    FILE *f;
    if (env && *env) {   /* "a,b,c" */
        const char *s = env;
        while (*s) {
            size_t k = strcspn(s, ", ;");
            if (k && i++ == n) { snprintf(host, hn, "%.*s", (int)(k < hn ? k : hn - 1), s); return 1; }
            s += k; while (*s == ',' || *s == ' ' || *s == ';') s++;
        }
        return 0;
    }
    bot_path(p, sizeof p, "bot_hub.txt");
    if (!(f = fopen(p, "r"))) return 0;
    while (fscanf(f, "%127s", w) == 1) {
        if (w[0] == '#') { int ch; while ((ch = fgetc(f)) != EOF && ch != '\n') {} continue; }
        if (i++ == n) { fclose(f); snprintf(host, hn, "%s", w); return 1; }
    }
    fclose(f);
    return 0;
}
static int hub_on(void) { char h[128]; return hub_line(0, h, sizeof h); }

/* this machine's name at the hub: data\bot_hub_id.txt, made once (the computer's name and a random tail) */
static const char *hub_id(void)
{
    static char id[64];
    char p[MAX_PATH], nm[48] = "";
    FILE *f;
    int i;
    if (id[0]) return id;
    bot_path(p, sizeof p, "bot_hub_id.txt");
    if ((f = fopen(p, "r")) != NULL) { if (fscanf(f, "%63s", id) != 1) id[0] = 0; fclose(f); }
    if (!id[0]) {
        const char *e = getenv("COMPUTERNAME");
        if (!e || !*e) e = getenv("HOSTNAME");
#ifdef H2_APP
        if (!e || !*e) e = "android";
#endif
        if ((!e || !*e) && (f = fopen("/etc/hostname", "r")) != NULL) { if (fscanf(f, "%47s", nm) != 1) nm[0] = 0; fclose(f); e = nm; }
        snprintf(nm, sizeof nm, "%s", e && *e ? e : "machine");
        snprintf(id, sizeof id, "%s-%04x", nm, (unsigned)((GetTickCount() ^ (uintptr_t)&id ^ (uintptr_t)p) & 0xFFFF));
        if ((f = fopen(p, "w")) != NULL) { fprintf(f, "%s\n", id); fclose(f); }
    }
    for (i = 0; id[i]; i++) if (!isalnum((unsigned char)id[i]) && id[i] != '-' && id[i] != '_' && id[i] != '.') id[i] = '_';
    return id;
}

/* connected to the n-th address, or INVALID_SOCKET (2 s to answer, 20 s for each send or receive after) */
static SOCKET hub_try(int n)
{
    char host[128], *colon;
    int port = HUB_PORT, r;
    struct addrinfo hints, *res = NULL;
    struct sockaddr_in to;
    SOCKET s;
    unsigned long nb = 1;
    WSAPOLLFD pf;
    if (!hub_line(n, host, sizeof host)) return INVALID_SOCKET;
    if ((colon = strchr(host, ':')) != NULL) { *colon = 0; port = atoi(colon + 1); }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return INVALID_SOCKET;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET; to.sin_port = htons((uint16_t)port);
    to.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    if ((s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET) return INVALID_SOCKET;
    ioctlsocket(s, FIONBIO, &nb);
    r = connect(s, (struct sockaddr *)&to, sizeof to);
    if (r != 0) {
        int err = 0;
        socklen_t el = sizeof err;
        memset(&pf, 0, sizeof pf); pf.fd = s; pf.events = POLLOUT;
        if (WSAPoll(&pf, 1, 2000) != 1 || getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el) || err) { closesocket(s); return INVALID_SOCKET; }
    }
    nb = 0; ioctlsocket(s, FIONBIO, &nb);
    {
#ifdef _WIN32
        DWORD tv = 20000;
#else
        struct timeval tv = { 20, 0 };
#endif
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);
    }
    return s;
}
static SOCKET hub_connect(void)
{
    LONG g = s_hub_good;
    SOCKET s;
    int i;
    if (g >= 0 && (s = hub_try((int)g)) != INVALID_SOCKET) return s;
    for (i = 0; i < 8; i++) {
        if (i == g) continue;
        if ((s = hub_try(i)) != INVALID_SOCKET) {
            if (i != g) bot_log("[BOT] hub: reached at address %d in data\\bot_hub.txt\n", i + 1);
            InterlockedExchange(&s_hub_good, i);
            return s;
        }
    }
    return INVALID_SOCKET;
}
static int hub_recv(SOCKET s, char *b, int n)
{
    int got = 0, r;
    while (got < n && (r = recv(s, b + got, n - got, 0)) > 0) got += r;
    return got == n;
}
static DWORD WINAPI hub_push_thread(LPVOID arg)
{
    MemSend *m = (MemSend *)arg;
    SOCKET s = hub_connect();
    int ok = 0;
    if (s != INVALID_SOCKET) {
        uint32_t head[2] = { HUB_PUSH, (uint32_t)m->n };
        char src[64] = "";
        snprintf(src, sizeof src, "%s", hub_id());
        ok = send(s, (const char *)head, 8, 0) == 8 && send(s, m->map, 64, 0) == 64 && send(s, src, 64, 0) == 64 &&
             send(s, m->buf, m->n, 0) == m->n;
        shutdown(s, SD_SEND); closesocket(s);
    }
    {
        static int said;
        if (!ok && said++ < 5) bot_log("[BOT] hub: could not send %s (no address in data\\bot_hub.txt answered)\n", m->map);
    }
    free(m->buf); free(m);
    return 0;
}
static void hub_push(const char *name, const char *path)
{
    FILE *f;
    MemSend *m;
    long n;
    if (!hub_on() || !(f = fopen(path, "rb"))) return;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    m = (MemSend *)calloc(1, sizeof *m);
    if (!m || n <= 0 || n > (8 << 20) || !(m->buf = (char *)malloc((size_t)n))) { fclose(f); free(m); return; }
    m->n = (int)fread(m->buf, 1, (size_t)n, f);
    fclose(f);
    snprintf(m->map, sizeof m->map, "%s", name);
    CloseHandle(CreateThread(NULL, 0, hub_push_thread, m, 0, NULL));
}
static void hub_file(char *out, size_t n, const char *name, int i)
{
    char dir[MAX_PATH];
    peer_file(dir, sizeof dir, name);   /* makes bot_memory\peer */
    bot_path(dir, sizeof dir, "bot_memory\\peer");
    snprintf(out, n, "%s\\hub_%s_%d.txt", dir, name, i);
}
static DWORD WINAPI hub_pull_thread(LPVOID arg)
{
    HubSlot *h = (HubSlot *)arg;
    SOCKET s = hub_connect();
    int got = 0, total = 0;
    uint32_t cnt = 0;
    if (s != INVALID_SOCKET) {
        uint32_t head[2] = { HUB_PULL, 0 };
        char src[64] = "", name[64] = "";
        snprintf(src, sizeof src, "%s", hub_id());
        snprintf(name, sizeof name, "%s", h->name);
        if (send(s, (const char *)head, 8, 0) == 8 && send(s, name, 64, 0) == 64 && send(s, src, 64, 0) == 64 &&
            hub_recv(s, (char *)&cnt, 4)) {
            uint32_t i;
            for (i = 0; i < cnt && i < HUB_MAXF; i++) {
                uint32_t len;
                char from[64], p[MAX_PATH], *buf;
                FILE *f;
                if (!hub_recv(s, (char *)&len, 4) || len > (8u << 20) || !hub_recv(s, from, 64)) break;
                if (!(buf = (char *)malloc(len ? len : 1))) break;
                if (len && !hub_recv(s, buf, (int)len)) { free(buf); break; }
                hub_file(p, sizeof p, h->name, got);
                if ((f = fopen(p, "wb")) != NULL) { fwrite(buf, 1, len, f); fclose(f); got++; total += (int)len; }
                free(buf);
            }
        }
        closesocket(s);
        bot_log("[BOT] hub: pulled %s: %d file(s) from other machines, %d KB\n", h->name, got, total / 1024);
    } else {
        static int said;
        if (said++ < 5) bot_log("[BOT] hub: could not pull %s (no address in data\\bot_hub.txt answered)\n", h->name);
    }
    h->n = got;
    InterlockedExchange(&h->state, got ? 2 : 0);
    return 0;
}
static void hub_pull(const char *name)
{
    int i;
    if (!hub_on()) return;
    for (i = 0; i < HUB_SLOTS; i++)
        if (InterlockedCompareExchange(&s_hub[i].state, 1, 0) == 0) {
            snprintf(s_hub[i].name, sizeof s_hub[i].name, "%s", name);
            s_hub[i].n = 0;
            CloseHandle(CreateThread(NULL, 0, hub_pull_thread, &s_hub[i], 0, NULL));
            return;
        }
}

/* merge what a pull brought in (the game's thread): this map's memory, or the melee file */
static void hub_poll(void)
{
    int i, k;
    for (i = 0; i < HUB_SLOTS; i++) {
        HubSlot *h = &s_hub[i];
        char p[MAX_PATH];
        if (h->state != 2) continue;
        if (!strcmp(h->name, "_fight")) {
            for (k = 0; k < h->n; k++) { hub_file(p, sizeof p, h->name, k); fight_merge(p); }
        } else if (s_mem_map[0] && !strcmp(h->name, s_mem_map)) {
            for (k = 0; k < h->n; k++) { hub_file(p, sizeof p, h->name, k); mem_merge(p); }
        } else if (s_mem_map[0]) {
            bot_log("[BOT] hub: %s came in after the map changed: not merged\n", h->name);
        } else continue;   /* no map yet: keep it until there is one */
        InterlockedExchange(&h->state, 0);
    }
}

/* merge another machine's melee distances: for each enemy + weapon pair the record with more tries wins */
static void fight_merge(const char *path)
{
    char line[400];
    FILE *f;
    int took = 0;
    if (!s_mk_loaded) fight_load();
    if (!(f = fopen(path, "r"))) return;
    while (fgets(line, sizeof line, f)) {
        unsigned e, w, v[MB_N * 2], mine = 0, theirs = 0;
        int b, n = sscanf(line, "melee %X %X %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u",
                          &e, &w, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12],
                          &v[13], &v[14], &v[15], &v[16], &v[17], &v[18], &v[19], &v[20], &v[21], &v[22], &v[23], &v[24], &v[25]);
        MKey *k;
        if (n != 2 + MB_N * 2 || !(k = mk_get(e, w))) continue;
        for (b = 0; b < MB_N; b++) { mine += k->tries[b]; theirs += v[b * 2]; }
        if (theirs > mine) {
            for (b = 0; b < MB_N; b++) { k->tries[b] = (uint16_t)v[b * 2]; k->hits[b] = (uint16_t)v[b * 2 + 1]; }
            took++;
        }
    }
    fclose(f);
    if (took) s_mk_dirty = 1;
    bot_log("[BOT] fight: merged another machine's melee distances: %d enemy + weapon pairs taken\n", took);
}

/* merge the other bot's memory for this map (the file it sent) into this one's */
static void mem_merge(const char *path)
{
    static int16_t idx[NAV_MAX];
    FILE *f = fopen(path, "r");
    Prog *pp;
    int pn = 0, ppn = 0, nodes = 0, links = 0, spots = 0, progs = 0, counts = 0, i;
    char line[160], kind[16];
    if (!f) return;
    pp = (Prog *)malloc(sizeof(Prog) * PROG_MAX);
    if (!pp) { fclose(f); return; }
    while (fgets(line, sizeof line, f)) {
        float x, y, z;
        int ea, eb, ef, pv, po, ps, pf, cnt, esc;
        if (chal_line(line, 1)) counts++;
        else if (sscanf(line, "prog %f %f %f %d %d %d %d", &x, &y, &z, &pv, &po, &ps, &pf) == 7) {
            if (ppn < PROG_MAX) {
                Prog *q = &pp[ppn++];
                q->x = x; q->y = y; q->z = z; q->veh = (uint8_t)pv; q->ok = (uint16_t)po; q->skip = (uint16_t)ps; q->fail = (uint16_t)pf;
            }
        } else if (sscanf(line, "node %f %f %f", &x, &y, &z) == 3) {
            if (s_nav_fixed) continue;       /* its map comes from the .nav file */
            int k, best = -1;
            float bd = 0.8f;
            V3 p = v3(x, y, z);
            if (pn >= NAV_MAX) continue;
            for (k = 0; k < s_nav_n; k++) {
                float d;
                if (fabsf(s_nav[k].z - z) > 1.0f) continue;
                d = dist2d(v3(s_nav[k].x, s_nav[k].y, s_nav[k].z), p);
                if (d < bd) { bd = d; best = k; }
            }
            if (best < 0 && s_nav_n < NAV_MAX) {
                memset(&s_nav[s_nav_n], 0, sizeof s_nav[0]);
                s_nav[s_nav_n].x = x; s_nav[s_nav_n].y = y; s_nav[s_nav_n].z = z;
                best = s_nav_n++; nodes++;
            }
            idx[pn++] = (int16_t)best;
        } else if (sscanf(line, "edge %d %d %d", &ea, &eb, &ef) == 3) {
            if (s_nav_fixed) continue;
            int a, b, k, have = -1;
            if (ea < 0 || eb < 0 || ea >= pn || eb >= pn) continue;
            a = idx[ea]; b = idx[eb];
            if (a < 0 || b < 0 || a == b) continue;
            if (!nav_link_ok(a, b)) { nav_bad_link("merge", a, b, ea, eb); continue; }
            for (k = 0; k < s_nav[a].n; k++) if (s_nav[a].nb[k] == b) have = k;
            if (have >= 0) {
                if (ef > s_nav[a].fail[have]) {
                    s_nav[a].fail[have] = (uint8_t)ef; counts++;
                    for (k = 0; k < s_nav[b].n; k++) if (s_nav[b].nb[k] == a) s_nav[b].fail[k] = (uint8_t)ef;
                }
            } else if (s_nav[a].n < NAV_NB && s_nav[b].n < NAV_NB) {
                s_nav[a].nb[s_nav[a].n] = (int16_t)b; s_nav[a].fail[s_nav[a].n++] = (uint8_t)ef;
                s_nav[b].nb[s_nav[b].n] = (int16_t)a; s_nav[b].fail[s_nav[b].n++] = (uint8_t)ef;
                links++;
            }
        } else if (sscanf(line, "spot %15s %f %f %f %d %d", kind, &x, &y, &z, &cnt, &esc) >= 5) {
            int k, sk, found = 0;
            float merge;
            for (sk = 0; sk < SPOT_KINDS && strcmp(kind, s_spot_names[sk]); sk++) {}
            if (sk >= SPOT_KINDS) continue;
            merge = sk == SPOT_ENEMY || sk == SPOT_HSEEN ? 4.0f : sk == SPOT_HKILL ? 3.0f : sk == SPOT_VSTUCK ? 3.0f : sk == SPOT_COVER || sk == SPOT_TGOOD || sk == SPOT_TBAD ? 2.0f : 1.5f;
            for (k = 0; k < s_spot_n && !found; k++)
                if (s_spots[k].kind == sk && dist3d(v3(s_spots[k].x, s_spots[k].y, s_spots[k].z), v3(x, y, z)) < merge) {
                    found = 1;
                    if (cnt > s_spots[k].count) { s_spots[k].count = cnt; counts++; }
                    if (sk == SPOT_VSTUCK && s_spots[k].esc < 0 && esc >= 0) { s_spots[k].esc = esc; counts++; }
                }
            if (!found && s_spot_n < MEM_SPOTS) {
                Spot *sp = &s_spots[s_spot_n++];
                sp->x = x; sp->y = y; sp->z = z; sp->kind = sk; sp->count = cnt; sp->esc = sk == SPOT_VSTUCK ? esc : -1;
                spots++;
            }
        } else if (!strncmp(line, "vtold ", 6)) {
            unsigned k, m;
            if (sscanf(line + 6, "%x %x", &k, &m) == 2 && vtold_mask(k) != (m & 0x1Fu)) { vtold_set(k, m & 0x1Fu); counts++; }
        } else if (!strncmp(line, "vdrove ", 7)) {
            unsigned k;
            if (sscanf(line + 7, "%x", &k) == 1 && !drove_has(k)) { drove_add(k); counts++; }
        } else if (!strncmp(line, "vvalue ", 7)) {
            unsigned k; float dm, sc; VVal *v;
            if (sscanf(line + 7, "%x %f %f", &k, &dm, &sc) == 3 && (v = vval_get(k, 1)) && v->secs < sc) { v->dmg = dm; v->secs = sc; counts++; }
        } else if (!strncmp(line, "wmi30 ", 6)) {
            unsigned k; float a[6]; int c[3]; WSpeed *w;
                if (sscanf(line + 6, "%x %f %f %d %f %f %d %f %f %d", &k, &a[0], &a[1], &c[0], &a[2], &a[3], &c[1], &a[4], &a[5], &c[2]) == 10 &&
                    (w = wspd_get(k, 1)) && w->cn[0] + w->cn[1] + w->cn[2] < c[0] + c[1] + c[2]) {
                    int j; for (j = 0; j < 3; j++) { w->cu[j] = a[j * 2]; w->cr[j] = a[j * 2 + 1]; w->cn[j] = c[j]; }
                counts++;
            }
        } else if (!strncmp(line, "wspd30 ", 7)) {
            unsigned k; float sp; int n; WSpeed *w;
            if (sscanf(line + 7, "%x %f %d", &k, &sp, &n) == 3 && (w = wspd_get(k, 1)) && w->n < n) { w->speed = sp; w->n = n; counts++; }
        } else if (!strncmp(line, "vside ", 6)) {
            unsigned vt;
            int vj, o[4], fl[4], k;
            if (sscanf(line + 6, "%x %d %d %d %d %d %d %d %d %d", &vt, &vj, &o[0], &o[1], &o[2], &o[3], &fl[0], &fl[1], &fl[2], &fl[3]) == 10) {
                VSide *v = vside_get(vt, vj, 1);
                if (v) for (k = 0; k < 4; k++) {
                    if (o[k] > v->ok[k]) { v->ok[k] = (uint16_t)o[k]; counts++; }
                    if (fl[k] > v->fail[k]) { v->fail[k] = (uint16_t)fl[k]; counts++; }
                }
            }
        }
    }
    fclose(f);
    /* the way forward: the larger counts where both have a point; the other's points past this one's end added */
    if (ppn && !s_mp) {
        if (!s_prog_n) {
            memcpy(s_prog, pp, sizeof(Prog) * ppn); s_prog_n = ppn; progs = ppn;
        } else {
            V3 last = prog_v(s_prog_n - 1);
            int j, best = -1;
            float bd = 6.0f;
            for (i = 0; i < s_prog_n; i++) {
                for (j = 0; j < ppn; j++) {
                    if (fabsf(pp[j].z - s_prog[i].z) > 2.0f || dist3d(v3(pp[j].x, pp[j].y, pp[j].z), prog_v(i)) > 3.0f) continue;
                    if (pp[j].ok > s_prog[i].ok) { s_prog[i].ok = pp[j].ok; counts++; }
                    if (pp[j].skip > s_prog[i].skip) { s_prog[i].skip = pp[j].skip; counts++; }
                    if (pp[j].fail > s_prog[i].fail) { s_prog[i].fail = pp[j].fail; counts++; }
                    break;
                }
            }
            for (j = 0; j < ppn; j++) {
                float d;
                if (fabsf(pp[j].z - last.z) > 3.0f) continue;
                d = dist3d(v3(pp[j].x, pp[j].y, pp[j].z), last);
                if (d < bd) { bd = d; best = j; }
            }
            if (best >= 0)
                for (j = best + 1; j < ppn && s_prog_n < PROG_MAX; j++) { s_prog[s_prog_n++] = pp[j]; progs++; }
        }
    }
    free(pp);
    if (nodes || links || spots || progs || counts) s_mem_dirty = 1;
    bot_log("[BOT] memory: merged the other bot's %s: +%d way-forward points (now %d), +%d route points, +%d links, "
            "+%d spots, %d counts raised\n", s_mem_map, progs, s_prog_n, nodes, links, spots, counts);
}

/* ---- driving round debris: under 0.5 moved in 1.5 s with the throttle on is stuck. Then 1.2 s in reverse and
 * 1.5 s forward, both with the camera (the steering) turned 70 degrees to one side, so it backs off and goes
 * round; the side swaps each time it sticks at the same place. Four times stuck within 3 of one place: get out.
 * Returns 0 = carry on, 1 = steering/throttle replaced, 2 = give the vehicle up. ---- */
static DWORD s_turn_until;
static float s_unstick_heading;
static V3 s_vstuck_pos;
static int s_vstuck_n;
/* debris it got stuck on while driving is a "vstuck" spot (shared with the other bot), with the side it got round on.
 * Driving on, a known spot ahead (2-15 along the heading, within 3 of the line) is passed 4.5 to one side: the side
 * that worked, else the side away from it. 2026-12-05: on Metropolis's bridge both bots hit the same wrecks every run. */
static V3 s_vs_at;
static float s_vs_side;
static DWORD s_vs_t, s_avoid_log;
static int vstuck_near(V3 at, float r)
{
    int i, best = -1;
    float bd = r;
    for (i = 0; i < s_spot_n; i++) {
        float d;
        if (s_spots[i].kind != SPOT_VSTUCK) continue;
        d = dist2d(v3(s_spots[i].x, s_spots[i].y, s_spots[i].z), at);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}
/* ---- boarders: an enemy on foot within the keep distance of the vehicle it drives -> 1.5 s full throttle away from
 * it, then back to the fight. The keep distance is learned per vehicle kind: 6, and 2 more each time an enemy took
 * the vehicle off it (vside job 5, fail[0] = times hijacked), 14 at most. 2026-12-05: on Metropolis the bots sat
 * still in Ghosts while Elites walked up and took them back. ---- */
static uint32_t s_last_drive_veh = 0xFFFFFFFFu, s_last_drive_tag;
static DWORD s_last_drive_t, s_flee_until, s_flee_log;
static float s_flee_yaw;
static float board_keep(uint32_t tag)
{
    VSide *v = vside_get(tag, 5, 0);
    int n = v ? v->fail[0] : 0;
    return 6.0f + 2.0f * (n < 4 ? n : 4);
}
/* two places in Uprising's last yard to shoot from a Ghost, each with a corner behind it: 1 = shooting, 2 = hurt, backing round
 * the corner until the shields are back; 0 = not here, or nobody shows there any more */
static uint32_t s_ride_veh = NONE_IDX;
static int s_yard, s_yard_at; static V3 s_yard_go; static float s_yard_look;
static int yard_left(float x0, float y0, float x1, float y1)      /* how many are alive in a box of the yard */
{
    uint32_t size, hw, data, q; int n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (q = 0; q < hw; q++) {
        uint32_t e = data + q * size, o; V3 at;
        if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.001f) continue;
        at = v3_at(o + 0x64);
        if (at.x > x0 && at.x < x1 && at.y > y0 && at.y < y1 && at.z > 8.0f && at.z < 16.0f) n++;
    }
    return n;
}
static int yard_brutes(void)      /* the ones that matter: Brutes alive in it */
{
    uint32_t size, hw, data, q; int n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 9;
    for (q = 0; q < hw; q++) {
        uint32_t e = data + q * size, o; V3 at;
        if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.001f || enemy_kind(o) != EK_BRUTE) continue;
        at = v3_at(o + 0x64); if (at.x > 180.0f && at.x < 224.0f && at.y > 10.0f && at.y < 62.0f && at.z > 8.0f && at.z < 16.0f) n++;
    }
    return n;
}
/* the ramp out of that yard's pit, between two rocks with little room to spare: a fixed line to drive, a point 1.6 ahead on it */
static int yard_rail(V3 vp, V3 *to, float *straight)
{
    static const float r[][2] = { { 221.6f, 43.4f }, { 218.6f, 46.2f }, { 212.5f, 51.5f }, { 209.3f, 54.2f }, { 208.0f, 56.3f }, { 207.0f, 57.9f }, { 205.4f, 58.3f }, { 204.1f, 57.4f }, { 203.2f, 55.8f }, { 201.4f, 52.5f }, { 201.2f, 46.0f },
        { 201.9f, 43.4f }, { 203.6f, 41.4f }, { 205.2f, 39.5f }, { 207.6f, 38.3f }, { 214.5f, 38.1f }, { 218.6f, 37.2f }, { 219.0f, 34.6f }, { 219.0f, 28.2f }, { 219.0f, 24.9f }, { 217.8f, 23.8f }, { 214.4f, 23.8f },
        { 212.2f, 21.6f }, { 210.6f, 20.0f }, { 208.8f, 18.9f }, { 200.0f, 18.9f }, { 197.4f, 18.0f }, { 195.0f, 16.0f }, { 193.8f, 13.6f }, { 191.0f, 9.6f }, { 189.9f, 7.0f }, { 188.3f, 4.6f }, { 183.0f, 3.6f }, { 180.6f, 5.0f }, { 180.4f, 8.4f }, { 178.0f, 10.2f }, { 173.0f, 11.8f } };      /* along the ledge, round its corner, over the bridge and down the far side */
    const int n = sizeof r / sizeof *r;
    int k, bk = -1; float bd = 2.2f, bt = 0, ahead = 1.6f;
    if (!cliffs_out() || s_sv_hi < 15 || vp.z < 9.0f || vp.z > 15.0f) return 0;
    for (k = 0; k + 1 < n; k++) {
        if (k >= 7 && vp.z < 12.3f) break;      /* under it, in the pit */
        float dx = r[k + 1][0] - r[k][0], dy = r[k + 1][1] - r[k][1], l2 = dx * dx + dy * dy, t = ((vp.x - r[k][0]) * dx + (vp.y - r[k][1]) * dy) / l2, d;
        t = t < 0 ? 0 : t > 1 ? 1 : t; d = hypotf(vp.x - r[k][0] - dx * t, vp.y - r[k][1] - dy * t);
        if (d < bd) { bd = d; bk = k; bt = t; }
    }
    if (bk < 0 || (bk == n - 2 && bt > 0.5f)) return 0;
    *straight = hypotf(r[bk + 1][0] - vp.x, r[bk + 1][1] - vp.y); if (*straight > 4.0f) ahead = 2.6f;
    for (k = bk; k + 1 < n; k++) {
        float dx = r[k + 1][0] - r[k][0], dy = r[k + 1][1] - r[k][1], l = hypotf(dx, dy), left = l * (1 - bt);
        if (ahead <= left || k + 2 == n) { bt += ahead / l; if (bt > 1) bt = 1; *to = v3(r[k][0] + dx * bt, r[k][1] + dy * bt, vp.z); return 1; }
        ahead -= left; bt = 0;
    }
    return 0;
}
static DWORD s_wave_rail;
static int yard_friend(void)      /* one of the Elites has come round the last corner */
{
    uint32_t size, hw, data, q;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (q = 0; q < hw; q++) {
        uint32_t e = data + q * size, o; V3 at;
        if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.001f || !strstr(tag_name(MEM32(o)), "\\elite\\")) continue;
        at = v3_at(o + 0x64); if (at.x > 190.0f && at.x < 215.5f && at.y > 12.0f && at.y < 26.0f && at.z > 11.0f && at.z < 16.0f) return 1;
    }
    return 0;
}
static int yard_wave(V3 me) { return s_walk_out && me.x < 212.5f && me.y < 23.0f && me.z > 12.0f; }      /* where its last Brutes step out */
static int yard_siege(V3 vp, float sh, int seen, DWORD now)
{
    static const struct { V3 lo, hi, spot, back; float look; } y[3] = {
        { { 214.0f, 38.0f, 11.8f }, { 242.0f, 50.0f, 18.0f }, { 221.5f, 42.8f, 13.0f }, { 232.0f, 41.5f, 14.5f }, 2.6f },       /* the bend at its entrance: the ramp and the two snipers */
        { { 194.0f, 43.0f, 12.6f }, { 205.0f, 57.5f, 16.0f }, { 201.0f, 48.0f, 13.0f }, { 199.5f, 56.0f, 13.0f }, -0.95f },     /* the ledge: the bridge */
        { { 196.0f, 36.0f, 8.0f }, { 224.0f, 61.5f, 13.4f }, { 210.0f, 52.0f, 9.7f }, { 211.5f, 53.0f, 9.8f }, -1.75f },         /* a Wraith won here: it does not fit up the ramp, but shells the bridge from the pit */
    };
    static DWORD life = 1, from[3], seen_t, said, step_t; static int done[3], was = -1, fwd;
    int k, ramp;
    if (strstr(s_mem_map, "08b_") && s_ng_tank == 2 && g_h2_ng_bsp == 0 && vp.x > 4.0f && vp.x < 58.0f && vp.y > -56.0f && vp.y < -8.0f) {
        /* the control room's front, in the Wraith he won: in the crowd he lived 10 s; from 20 off its shells reach all of it. Backwards
         * out, nose on them; behind the southern rock when hurt */
        static DWORD t0, said8, none8, was8, see8; int left = yard_left(-2.0f, -46.0f, 33.0f, -8.0f);
        if (now - was8 > 3000) { t0 = none8 = see8 = now; s_yard = 1; }
        if (seen || sh < 0.95f || vp.x > 47.0f) see8 = now;
        was8 = now; if (left > 0) none8 = now;
        if (vp.x < 17.0f && left <= 1 && !seen && now - see8 > 700) {      /* the front is won (himself counts): the door is too narrow for the tank */
            if (now > s_exit_until + 3000) { s_exit_until = now + 900; s_turret_left = s_ride_veh; bot_log("[BOT] yard: at the door, nobody left: out of the tank\n"); }
            return s_yard = 0;
        }
        if (now - none8 > 5000 || now - see8 > (left <= 1 ? 1500u : 9000u) || now - t0 > 400000) { if (s_yard) bot_log("[BOT] yard: the front is clear (%d left)\n", left); return s_yard = 0; }
        if (sh < 0.45f) s_yard = 2; else if (sh > 0.95f) s_yard = 1;
        s_yard_at = 0; s_yard_look = 2.95f;
        s_yard_go = s_yard == 2 ? v3(54.0f, -39.0f, 13.0f) : v3(40.0f, -29.0f, 12.2f);
        if (now - said8 > 5000) { said8 = now; bot_log("[BOT] yard: %s at %.1f %.1f, shields %.2f, %d left there, %s\n", s_yard == 2 ? "farther back" : "shelling", vp.x, vp.y, sh, left, seen ? "one in sight" : "none in sight"); }
        return s_yard;
    }
    if (!cliffs_out() || s_sv_hi < 15) return s_yard = 0;
    static V3 last_at; static DWORD last_t; int jumped = last_t && dist2d(vp, last_at) > 6.0f && now - last_t < 8000;      /* back at the save: a death in a vehicle is not always counted */
    last_at = vp; last_t = now;
    if (jumped || life != s_life_t || (vp.x > 236.0f && now - from[0] > 9000)) { life = s_life_t; done[0] = done[1] = done[2] = 0; from[0] = from[1] = from[2] = 0; was = -1; fwd = 0; }
    for (k = 0; k < 3; k++) if ((k == 2) == (s_ng_tank == 2) && vp.x > y[k].lo.x && vp.y > y[k].lo.y && vp.z > y[k].lo.z && vp.x < y[k].hi.x && vp.y < y[k].hi.y && vp.z < y[k].hi.z) break;
    ramp = yard_left(196.0f, 47.0f, 211.0f, 62.0f);
    if (s_ng_tank == 2 && vp.x < 224.0f && now > s_exit_until + 3000 && (done[2] || (vp.z > 11.4f && vp.y > 55.5f))) { s_exit_until = now + 900; s_turret_left = s_ride_veh; bot_log("[BOT] yard: this tank goes nowhere from here: out\n"); }
    if (k == 3 || done[k] || (k == 1 && ((ramp && was != 1) || (s_ride_veh != NONE_IDX && object_ptr(s_ride_veh) && MEMF(object_ptr(s_ride_veh) + 0xEC) < 0.5f)))) return s_yard = 0;
    if (!from[k]) from[k] = now;
    if (was != k) { was = k; seen_t = now; s_yard = 1; s_yard_at = k; }
    if (seen) seen_t = now;
    if (sh < 0.5f) s_yard = 2; else if (s_yard != 1 && sh > 0.95f) { s_yard = 1; seen_t = now; }
    s_yard_go = s_yard == 2 ? y[k].back : y[k].spot; s_yard_look = y[k].look;
    if (k == 0 && s_yard == 1 && fwd) s_yard_go = v3(219.8f, 45.1f, 13.0f);
    if (dist2d(vp, s_yard_go) > 3.0f && now - seen_t > 3000) seen_t = now - 3000;
    if (k == 0 && s_yard == 1 && sh > 0.95f && ramp && now - seen_t > 6000 && now - step_t > 6000 && now - from[0] < 150000) {      /* they wait at the ramp: show himself at the top of the bank, then back at the bend */
        fwd = !fwd; step_t = seen_t = now; bot_log("[BOT] yard: %d left at the ramp: %s\n", ramp, fwd ? "on to the top of the bank" : "back at the bend");
    }
    if (k == 2 && s_yard == 1 && sh > 0.95f && now - from[k] > (yard_left(180.0f, 10.0f, 224.0f, 62.0f) <= 2 ? 25000u : 120000u) && yard_left(180.0f, 10.0f, 224.0f, 62.0f) <= 3 && yard_left(vp.x - 6.0f, vp.y - 6.0f, vp.x + 6.0f, vp.y + 6.0f) <= 1) from[k] = now - 241000;      /* so few left (himself counts when that near): out, and run for it */
    if ((s_yard == 1 && sh > 0.95f && now - seen_t > 9000) || now - from[k] > 240000) {
        done[k] = 1; bot_log("[BOT] yard: %s at spot %d after %lu s: driving on\n", now - from[k] > 240000 ? "long enough" : "nobody shows any more", k + 1, (unsigned long)((now - from[k]) / 1000)); if (k == 2) { s_exit_until = now + 900; s_turret_left = s_ride_veh; } return s_yard = 0;
    }
    if (now - said > 5000) { said = now; bot_log("[BOT] yard: %s at %.1f %.1f, shields %.2f, %s, spot %d\n", s_yard == 2 ? "back round the corner" : "shooting", vp.x, vp.y, sh, seen ? "one in sight" : "none in sight", k + 1); { int q = yard_left(180.0f, 10.0f, 224.0f, 62.0f); bot_log("[BOT] yard: %d alive in it, %d of them at the ramp\n", q, ramp); } }
    return s_yard;
}
static int board_flee(V3 vp, uint32_t tag, const Enemy *en, int n_en, DWORD now)
{
    float keep = board_keep(tag), bd = keep;
    int i, b = -1;
    for (i = 0; i < n_en; i++) {
        float d;
        if (MEM32(en[i].obj + 0x14) != 0xFFFFFFFFu || fabsf(en[i].at.z - vp.z) > 3.0f) continue;
        if ((d = dist2d(en[i].at, vp)) < bd) { bd = d; b = i; }
    }
    if (b >= 0 && now >= s_flee_until) {
        s_flee_until = now + 1500;
        s_flee_yaw = atan2f(vp.y - en[b].at.y, vp.x - en[b].at.x);
        if (now - s_flee_log > 3000) {
            s_flee_log = now;
            bot_log("[BOT] driving: an enemy on foot %.1f away (keeping %.0f from boarders in %08X): pulling away\n", bd, keep, tag);
        }
    }
    return now < s_flee_until;
}
/* Regret's flying throne: climb on (as with any vehicle an enemy sits in), then punch until he is done for */
static DWORD s_throne_scan, s_throne_said;
static int is_throne(uint32_t idx)
{
    uint32_t o = idx != NONE_IDX ? object_ptr(idx) : 0;
    const char *n = o ? tag_name(MEM32(o)) : NULL;
    return n && strstr(n, "gravity_throne") != NULL;
}
static void board_check(int in_vehicle, const Enemy *en, int n_en, DWORD now)
{
    int i;
    if (in_vehicle || s_last_drive_veh == 0xFFFFFFFFu) return;
    if (now - s_last_drive_t < 2000 && now > s_exit_until + 500)          /* out, and not by holding X itself */
        for (i = 0; i < n_en; i++)
            if (MEM32(en[i].obj + 0x14) == s_last_drive_veh) {
                VSide *v = vside_get(s_last_drive_tag, 5, 1);
                if (v && v->fail[0] < 60000) { v->fail[0]++; s_mem_dirty = 1; }
                bot_log("[BOT] memory: an enemy took vehicle %08X off it (%d times): keeping boarders %.0f away from now\n",
                        s_last_drive_tag, v ? v->fail[0] : 0, board_keep(s_last_drive_tag));
                break;
            }
    s_last_drive_veh = 0xFFFFFFFFu;
}

/* the point beside a spot is on ground someone went over (within 6 of a way-forward point, about level) */
static int avoid_ground_ok(float px, float py, float z)
{
    int i;
    for (i = 0; i < s_prog_n; i++)
        if (fabsf(s_prog[i].x - px) < 6.0f && fabsf(s_prog[i].y - py) < 6.0f && fabsf(s_prog[i].z - z) < 3.0f &&
            dist2d(prog_v(i), v3(px, py, z)) < 6.0f) return 1;
    return s_prog_n == 0;
}
/* 2026-12-05: Captain circled a spot "5 ahead" for 12 s in the Scorpion and went over the side of the road: a spot
 * is avoided for 4 s at most (then left alone 15 s), and only towards known ground */
static int s_avoid_spot = -1;
static DWORD s_avoid_t0, s_avoid_skip_until;
static int s_avoid_skip = -1;
static int drive_avoid(V3 vp, float *hy, DWORD now)
{
    float fx = cosf(*hy), fy = sinf(*hy), best_al = 15.0f, side, lat_b = 0;
    int i, b = -1;
    for (i = 0; i < s_spot_n; i++) {
        float dx, dy, al, lat;
        if (s_spots[i].kind != SPOT_VSTUCK || fabsf(s_spots[i].z - vp.z) > 4.0f) continue;
        if (i == s_avoid_skip && now < s_avoid_skip_until) continue;
        dx = s_spots[i].x - vp.x; dy = s_spots[i].y - vp.y;
        al = dx * fx + dy * fy; lat = dx * -fy + dy * fx;          /* lat > 0: the spot is on the left */
        if (al > 2.0f && al < best_al && fabsf(lat) < 3.0f) { best_al = al; b = i; lat_b = lat; }
    }
    if (b < 0) { s_avoid_spot = -1; return 0; }
    if (b != s_avoid_spot) { s_avoid_spot = b; s_avoid_t0 = now; }
    if (now - s_avoid_t0 > 4000) {
        bot_log("[BOT] driving: 4 s round the stuck spot at %.1f %.1f and not past it: driving on\n", s_spots[b].x, s_spots[b].y);
        s_avoid_skip = b; s_avoid_skip_until = now + 15000; s_avoid_spot = -1;
        return 0;
    }
    side = s_spots[b].esc == 0 ? 1.0f : s_spots[b].esc == 1 ? -1.0f : lat_b > 0 ? -1.0f : 1.0f;
    {
        float px = s_spots[b].x + -fy * side * 4.5f, py = s_spots[b].y + fx * side * 4.5f;
        if (!avoid_ground_ok(px, py, s_spots[b].z)) {
            side = -side;
            px = s_spots[b].x + -fy * side * 4.5f; py = s_spots[b].y + fx * side * 4.5f;
            if (!avoid_ground_ok(px, py, s_spots[b].z)) return 0;   /* neither side known: drive on */
        }
        *hy = atan2f(py - vp.y, px - vp.x);
    }
    if (now - s_avoid_log > 3000) {
        s_avoid_log = now;
        bot_log("[BOT] driving: where it got stuck before (%.1f %.1f, %d times) is %.0f ahead: round it on the %s%s\n",
                s_spots[b].x, s_spots[b].y, s_spots[b].count, best_al, side > 0 ? "left" : "right",
                s_spots[b].esc >= 0 ? " (the side that worked)" : "");
    }
    return 1;
}
static int s_drive_noavoid;   /* driving the gunner along the road: no early swerve round remembered stuck spots */

/* Live look ahead while driving (2026-12-05, the user: debris changes game to game, so watch it, don't remember it).
 * Reads the object table only (no ray test: an object ray test nudged resting physics objects on one PC and split
 * the co-op worlds). Vehicles (1), scenery (6) and crates (11) whose bounding sphere (+0x30 centre, +0x3C radius)
 * lies in the path ahead: steer for the nearer free side of the nearest one and slow down. */
static int drive_obstacle(V3 vp, float *hy, float *thr, DWORD now)
{
    static DWORD said_t; static uint32_t said_tag;
    const float half = s_solo && s_tight_ride ? 0.8f : 1.4f, look = 14.0f;
    float fx = cosf(*hy), fy = sinf(*hy), best_al = look, b_lat = 0, b_r = 0;
    uint32_t size, hw, data, i, b_tag = 0;
    int b_type = -1, on = 0;
    float oal[24], olat[24], orr[24];
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, o;
        int t;
        float cx, cy, cz, r, dx, dy, al, lat;
        if (!MEM16(e)) continue;
        t = MEM8(e + 3);
        if (t != 1 && t != 6 && t != 11) continue;
        if (t == 6 && s_solo && s_tight_ride) continue;      /* the floor map went round that already */
        if (!(o = MEM32(e + 8)) || MEM32(o + 0x14) != NONE_IDX) continue;     /* attached (a turret, a seat): skip */
        if (drive_on() && ng_obs_has(v3_at(o + 0x30))) continue;      /* it stands: the way goes round it already */
        cx = MEMF(o + 0x30); cy = MEMF(o + 0x34); cz = MEMF(o + 0x38); r = MEMF(o + 0x3C);
        if (!(r > 0.3f && r < 6.0f) || fabsf(cz - vp.z) > 3.0f) continue;     /* no buildings or the ground itself */
        if (s_solo && t == 6 && r > 2.0f) r *= 0.35f;                        /* a tree: its sphere is the crown, the trunk is in the way (the park: a Ghost swerved round empty air for a minute) */
        if (s_solo && s_tight_ride && t == 11 && r < 0.8f) continue;             /* a Ghost pushes a small crate aside */
        if (s_solo && s_ng_tank && t != 1 && r < 1.0f) continue;             /* a tank: small debris is pushed aside */
        dx = cx - vp.x; dy = cy - vp.y;
        if (dx * dx + dy * dy < 2.6f * 2.6f) continue;                       /* the bot's own vehicle */
        al = dx * fx + dy * fy; lat = dx * -fy + dy * fx;                    /* lat > 0: on the left */
        if (on < 24 && al > -1.0f && al - r < look && fabsf(lat) < 14.0f) { oal[on] = al; olat[on] = lat; orr[on] = r; on++; }
        if (al < 1.0f || al - r > best_al || fabsf(lat) > r + half) continue;
        best_al = al - r; b_lat = lat; b_r = r; b_tag = MEM32(o); b_type = t;
    }
    if (b_type < 0) return 0;
    if (drive_on() && ng_on()) {
        /* everything ahead at once: the free lane nearest to straight on, with floor under it, and the same lane as before when it is
         * still free. One thing at a time sent him from a Shadow to a crate and back, into the gap between them (Outskirts' last tunnel, 2026-12-28) */
        static float keep_x, keep_y; static DWORD keep_t;
        float at = best_al + b_r, best_c = 1e9f, best_o = 0, o_;
        int j, me_n = ng_near(vp, 1.5f, 1.8f);
        if (at < 4.0f) at = 4.0f;
        for (o_ = -10.0f; o_ <= 10.01f; o_ += 0.5f) {
            V3 p = v3(vp.x + fx * at - fy * o_, vp.y + fy * at + fx * o_, vp.z);
            float c = fabsf(o_);
            int n;
            for (j = 0; j < on; j++) if (fabsf(oal[j] - at) < orr[j] + 3.0f && fabsf(olat[j] - o_) < orr[j] + 0.9f) break;
            if (j < on || (n = ng_near(p, 0.6f, 2.0f)) < 0) continue;
            if (me_n >= 0 && !ng_line(me_n, n)) c += 5.0f;
            if (now - keep_t < 1500) { float kx = p.x - keep_x, ky = p.y - keep_y, kl = fabsf(kx * -fy + ky * fx); c += kl < 3.0f ? kl * 0.5f : 3.0f; }
            if (c < best_c) { best_c = c; best_o = o_; }
        }
        if (best_c < 1e8f) {
            keep_x = vp.x + fx * at - fy * best_o; keep_y = vp.y + fy * at + fx * best_o; keep_t = now;
            *hy = atan2f(keep_y - vp.y, keep_x - vp.x);
            if (*thr > 0.7f && best_al < 4.0f) *thr = 0.7f;
            if (now - said_t > 2000) { said_t = now; bot_log("[BOT] driving: %d things ahead: the free lane %.1f to the %s, %.1f ahead\n", on, fabsf(best_o), best_o > 0 ? "left" : "right", at); }
            return 1;
        }
    }
    {
        /* pass on the side that needs the smaller turn: the obstacle's centre left of the line -> go right */
        float side = b_lat > 0 ? -1.0f : 1.0f, off = b_r + half + 0.8f, al = best_al + b_r;
        float px = vp.x + fx * al + -fy * (b_lat + side * off), py = vp.y + fy * al + fx * (b_lat + side * off);
        *hy = atan2f(py - vp.y, px - vp.x);
        if (*thr > 0.55f && !(s_solo && best_al > 6.0f)) *thr = 0.55f;
        if (b_tag != said_tag || now - said_t > 3000) {
            said_tag = b_tag; said_t = now;
            bot_log("[BOT] driving: %s %08X %.1f ahead (size %.1f, %.1f %s of the line): passing on the %s\n",
                    b_type == 1 ? "a vehicle" : b_type == 11 ? "a crate" : "scenery", b_tag, best_al, b_r,
                    fabsf(b_lat), b_lat > 0 ? "left" : "right", side > 0 ? "left" : "right");
        }
    }
    return 1;
}

static int drive_unstick(V3 vp, float yaw, float *hy, float *thr, DWORD now)
{
    /* got round a stuck spot: 6 from it within 10 s of backing off -> that side worked */
    if (s_vs_t && now >= s_turn_until) {
        if (dist2d(vp, s_vs_at) > 6.0f) {
            int k = vstuck_near(s_vs_at, 3.0f);
            if (k >= 0 && s_spots[k].esc != (s_vs_side > 0 ? 0 : 1)) {
                s_spots[k].esc = s_vs_side > 0 ? 0 : 1; s_mem_dirty = 1;
                bot_log("[BOT] memory: got round the vehicle stuck spot at %.1f %.1f on the %s\n", s_spots[k].x, s_spots[k].y,
                        s_vs_side > 0 ? "left" : "right");
            }
            s_vs_t = 0;
        } else if (now - s_vs_t > 10000) s_vs_t = 0;
    }
    /* the stuck check runs first (auto102, 2026-12-06 Metropolis: Chief's tank sat wedged against scenery for 6 min
     * because the look-ahead below kept "passing on the left" and returned before this check ever ran) */
    if (*thr > 0 && now >= s_turn_until && (int)(now - s_drive_stuck_t) > (s_solo && s_ng_tank ? 3500 : 1500)) {        /* a tank turns on the spot first */
        if (dist2d(vp, s_drive_stuck_pos) < 0.5f) {
            float side;
            if (s_solo && s_ng_tank != 1 && ng_on()) {      /* a way too narrow for it (the tunnel out of Metropolis' park, 3 wide): the rest on foot */
                V3 l = v3(vp.x - sinf(*hy) * 2.6f, vp.y + cosf(*hy) * 2.6f, vp.z), r = v3(vp.x + sinf(*hy) * 2.6f, vp.y - cosf(*hy) * 2.6f, vp.z);
                if (ng_near(l, 0.6f, 1.5f) < 0 && ng_near(r, 0.6f, 1.5f) < 0) {
                    bot_log("[BOT] driving: stuck at %.1f %.1f in a narrow way: on foot from here\n", vp.x, vp.y);
                    s_vstuck_n = 0; s_drive_stuck_t = now;
                    return 3;
                }
            }
            if (dist2d(vp, s_vstuck_pos) < 3.0f) s_vstuck_n++; else { s_vstuck_n = 1; s_vstuck_pos = vp; }
            int vk = s_solo && s_ng_tank == 1 ? vstuck_near(vp, 3.0f) : -1;      /* the same place 72 times (the bend at the end of Metropolis' tunnel): out at the second time */
            if (vk >= 0 && s_spots[vk].count > 24 && s_vstuck_n < 7) s_vstuck_n = s_vstuck_n >= 2 ? 8 : s_vstuck_n;
            if (s_vstuck_n >= (s_solo && (s_ng_tank || cliffs_out()) ? 8 : 4) || (s_solo && !cliffs_out() && s_wedge_t && dist3d(vp, s_wedge_at) < 7.0f && now - s_wedge_t < 900000) || (s_solo && !s_ng_tank && !cliffs_out() && s_vstuck_n >= 3 && vstuck_near(vp, 3.0f) >= 0 && s_spots[vstuck_near(vp, 3.0f)].count >= 4)) {      /* a spot known for it: on foot sooner */
                bot_log("[BOT] driving: stuck %d times at %.1f %.1f: giving this vehicle up\n", s_vstuck_n, vp.x, vp.y);
                s_vstuck_n = 0; s_drive_stuck_t = now;
                return 2;
            }
            side = (s_vstuck_n & 1) ? 1.0f : -1.0f;
            {   /* a place it got stuck before: first the side that got it round then */
                int k = vstuck_near(vp, 3.0f);
                if (k >= 0 && s_spots[k].esc >= 0 && s_vstuck_n == 1) side = s_spots[k].esc == 0 ? 1.0f : -1.0f;
            }
            mem_spot(SPOT_VSTUCK, vp); s_drv_bad++;
            s_vs_at = vp; s_vs_side = side; s_vs_t = now;
            s_unstick_heading = wrap(yaw + side * 1.2f);
            s_reverse_until = now + 1200; s_turn_until = now + 2700;
            bot_log("[BOT] driving: stuck at %.1f %.1f (%d here): backing off and round to the %s\n", vp.x, vp.y, s_vstuck_n,
                    side > 0 ? "left" : "right");
        }
        s_drive_stuck_pos = vp; s_drive_stuck_t = now;
    }
    if (now < s_turn_until) {
        *hy = s_unstick_heading;
        *thr = now < s_reverse_until ? -0.9f : 0.8f;
        return 1;
    }
    /* remembered stuck spots are no longer steered round (debris differs per game): a live look ahead instead */
    if (*thr > 0.2f && drive_obstacle(vp, hy, thr, now)) return 1;
    return 0;
}

/* ---- turning in a vehicle: how fast it looks round for each stick position, learned per kind of vehicle. The game's
 * curve is steep: a Scorpion's turret, 2026-12-25: 0.3 of the stick nothing, 0.5 0.04 rad/s, 0.7 0.15, 0.8 0.37. Taken for
 * a straight line, the aim stopped 0.1 rad beside a Ghost and the gun never fired. The stick is looked up from the turn
 * rate wanted: 4 times the error a second plus the rate the target's bearing changes. ---- */
typedef struct { uint32_t tag; float r[2][8]; int n[2]; } VTurn;      /* [across, up and down][0.3 .. 1.0 of the stick] */
static float vturn_stick(const float *r, float w)
{
    float a = fabsf(w), lo = 0, s = 0.3f;
    int i;
    for (i = 0; i < 8; i++) {
        float hi = r[i] > lo + 0.002f ? r[i] : lo + 0.002f;
        if (a <= hi) { s = i ? 0.3f + 0.1f * (i - 1 + (a - lo) / (hi - lo)) : 0.3f * a / hi; break; }
        lo = hi; s = 1.0f;
    }
    if (s > 1.0f) s = 1.0f;
    return w < 0 ? -s : s;
}
static void vturn(uint32_t tag, uint32_t unit, float yaw, float pitch, float want_yaw, float want_pitch, float *sx, float *sy, DWORD now)
{
    static const float prior[8] = { 0.004f, 0.012f, 0.035f, 0.075f, 0.16f, 0.38f, 0.7f, 1.2f };
    static VTurn v[8];
    static int vn;
    static DWORD t0; static float y0, p0, wy0, wp0, fy, fp, hs[2];
    static DWORD hold_t[2], mark_t[2]; static float mark[2];
    static uint32_t u0 = NONE_IDX, tag0;
    float dt = (float)(now - t0) / 1000.0f, st[2], ang[2];
    int i, j;
    VTurn *e = NULL;
    for (i = 0; i < vn; i++) if (v[i].tag == tag) e = &v[i];
    if (!e) {
        e = &v[vn < 8 ? vn++ : 7];
        memset(e, 0, sizeof *e); e->tag = tag;
        for (j = 0; j < 8; j++) e->r[0][j] = e->r[1][j] = prior[j];
    }
    if (dt < 0.005f) return;
    if (dt > 0.3f || u0 != unit || tag0 != tag) { fy = fp = 0; hold_t[0] = hold_t[1] = now; mark_t[0] = mark_t[1] = 0; }
    else { fy += (wrap(want_yaw - wy0) / dt - fy) * 0.15f; fp += ((want_pitch - wp0) / dt - fp) * 0.15f; }
    fy = clampf(fy, -0.8f, 0.8f); fp = clampf(fp, -0.4f, 0.4f);
    st[0] = -vturn_stick(e->r[0], 4.0f * wrap(want_yaw - yaw) + fy);
    st[1] = vturn_stick(e->r[1], 4.0f * (want_pitch - pitch) + fp);
    ang[0] = yaw; ang[1] = pitch;
    for (j = 0; j < 2; j++) {          /* the stick held about the same for 0.15 s: the turn over the next 0.12 s is that position's */
        if (fabsf(st[j] - hs[j]) > 0.06f) { hs[j] = st[j]; hold_t[j] = now; mark_t[j] = 0; }
        else if (now - hold_t[j] > 150 && fabsf(hs[j]) > 0.27f) {
            if (!mark_t[j]) { mark_t[j] = now; mark[j] = ang[j]; }
            else if (now - mark_t[j] >= 120) {
                float r = (j ? ang[1] - mark[1] : -wrap(ang[0] - mark[0])) * 1000.0f / (float)(now - mark_t[j]) * (hs[j] < 0 ? -1.0f : 1.0f);
                i = (int)((fabsf(hs[j]) - 0.3f) * 10.0f + 0.5f);
                if (i < 0) i = 0;
                if (i > 7) i = 7;
                if (r > -0.02f && r < 6.0f) {
                    if (r < 0.001f) r = 0.001f;
                    e->r[j][i] += (r - e->r[j][i]) * 0.2f;
                    if (++e->n[j] == 40 || e->n[j] % 1000 == 0)
                        bot_log("[BOT] aim: %s %s: %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f rad/s at 0.3 .. 1.0 of the stick\n", tag_name(tag), j ? "up and down" : "across",
                                e->r[j][0], e->r[j][1], e->r[j][2], e->r[j][3], e->r[j][4], e->r[j][5], e->r[j][6], e->r[j][7]);
                }
                mark_t[j] = now; mark[j] = ang[j];
            }
        }
    }
    *sx = st[0]; *sy = st[1];
    t0 = now; wy0 = want_yaw; wp0 = want_pitch; u0 = unit; tag0 = tag;
}

#ifdef H2_BOT_REMOTE
static V3 remote_eye(V3 *fwd);
static int remote_single(const char *key);
static void remote_look(float yerr, float perr, float track, float *sx, float *sy, DWORD now);
#endif
/* one decision: fills s_out_* (or clears s_have_out when the bot leaves the pad alone) */
static void bot_step(DWORD now)
{
#ifdef H2_BOT_REMOTE
    V3 fwd, cam = remote_eye(&fwd), me,
#else
    V3 cam = v3_at(cam_addr()), fwd = v3_at(cam_addr() + 0xC), me,
#endif
         eye, lead = { 0 }, move = { 0 };
    uint32_t mine, leader, mine_idx, leader_idx, vehicle, lead_vehicle = NONE_IDX;
    float yaw, pitch, want_yaw, want_pitch, yerr, perr, dl = 0;
    int my_team, moving = 0, facing_set = 0, in_vehicle, n_en, i, hold_x = 0, bus = 0, steer_only = 0;
    int cap_have = 0, cap_drive = 0, cap_hold = 0, nogun_alone = 0, aim_target = 0, lane_now = 0, sword = 0;
    V3 cap_g = { 0 };
    Enemy en[LOS_MAX], *target = NULL, *hidden = NULL;
    static V3 last_me, last_lead;
    int mode;

    s_have_out = 0;
    s_route_was = s_route_used; s_route_used = 0;
    if (s_mode <= BOT_OFF) return;
    s_mem_on = SET(S_MEMORY) != 0;
    mem_check_map(now);
    if (s_peer_ready && s_mem_map[0] && !strcmp(s_peer_map, s_mem_map) && InterlockedExchange(&s_peer_ready, 0)) {
        char pp[MAX_PATH];
        peer_file(pp, sizeof pp, s_mem_map);
        mem_merge(pp);
    }
#if BOT_PAD == 0
    hub_poll();
#endif
    mode = s_mode == BOT_AUTO ? s_auto_sub : s_mode;
    {
        uint32_t gopt = MEM32(0x4F3218);
        int mp = gopt && MEM32(gopt + 8) == 2;
        if (mp != s_mp) bot_log("[BOT] %s\n", mp ? "multiplayer: the other players are the enemies (deathmatch). Slayer: the score is kills "
                                             "(first to the limit wins), a death only costs the respawn: hunt the nearest enemy, "
                                             "fight, take cover only to get shields back" : "campaign");
        if (mp && !s_mp) s_adapt_push = s_adapt_cover = 0;   /* no campaign caution in slayer */
        s_mp = mp;
        {   /* a team game: the variant's team flag */
            int tg = mp && (MEM32(gopt + 0x184) & 1) != 0;
            if (tg != s_team) bot_log("[BOT] team: %s\n", tg ? "a team game: teammates are never targets; pairs, callouts, focus fire, trades (the team guide)" : "no teams (free-for-all)");
            s_team = tg;
        }
        if (s_mp && s_prog_n) {
            /* 2026-12-07 a test PC: 1024 way-forward points on Ivory Tower and Lockout, a campaign idea with no meaning
             * in a deathmatch. Dropped (the file loses them at the next save); it roams the route map instead */
            bot_log("[BOT] multiplayer: %d way-forward points dropped (no way forward in a deathmatch: roaming the route map)\n", s_prog_n);
            s_prog_n = 0; s_prog_at = -1; s_lead_i = 0;
            cap_reset();
            s_mem_dirty = 1;
        }
    }
    if (s_mp) dm_scores(NONE_IDX, now);   /* also while dead: who killed it is read from the score times */
    if (!find_units(&mine, &leader, &mine_idx, &leader_idx, cam)) return;
    s_mine_obj = mine;
    if (s_mp && leader && (s_team || SET(S_FFA) != 0 || MEM16(leader + 0x138) != MEM16(mine + 0x138))) { leader = 0; leader_idx = NONE_IDX; }
    /* the other player dead (no unit, or a body with no health and no shields): on its own until they respawn */
    {
        static int was_alone = -1;
        int alone = !leader || (MEMF(leader + 0xEC) <= 0.0f && MEMF(leader + 0xF0) <= 0.0f);
        {   /* nobody else in this level so far, and it leads: the whole campaign is its own */
            static char lm[64]; static int had;
            int solo;
            if (strcmp(lm, s_mem_map)) { snprintf(lm, sizeof lm, "%s", s_mem_map); had = 0; }
            if (leader) had = 1;
            solo = !s_mp && s_mode == BOT_LEAD && !had && s_mem_map[0];
            if (solo != s_solo) bot_log("[BOT] solo campaign: %s\n", solo ? "on (slayer fighting, floor map, the level's own squads as the way)" : "off");
            s_solo = solo; s_think_t = GetTickCount(); s_solo_me = v3_at(mine + (MEM32(mine + 0x14) != NONE_IDX ? 0x30 : 0x64));
        }
        if (alone) leader = 0;
        if (alone != was_alone) {
            if (was_alone >= 0) bot_log(alone ? "[BOT] the other player is down: on my own (holding, cover early)\n"
                                              : "[BOT] the other player is back\n");
            was_alone = alone;
            s_hold_set = 0;
        }
        s_alone = alone;
    }
    me = v3_at(mine + (MEM32(mine + 0x14) != NONE_IDX ? 0x30 : 0x64));
    vehicle = MEM32(mine + 0x14);
    in_vehicle = vehicle != NONE_IDX && object_ptr(vehicle) != 0 && (int16_t)MEM16(mine + 0x1FC) >= 0;   /* in a seat */
    if (in_vehicle) s_in_veh_t = now;
    {   /* can it hurt armour? (target order: Wraith, Ghost, Banshee first when it can) */
        uint32_t hwi, hwo = current_weapon(mine, &hwi);
        s_heavy = in_vehicle || (hwo && (strstr(tag_name(MEM32(hwo)), "rocket_launcher") || strstr(tag_name(MEM32(hwo)), "flak_cannon")));
    }
    eye = in_vehicle ? v3_at(mine + 0x30) : cam;
    if (in_vehicle) eye.z += 0.3f;
    my_team = (int16_t)MEM16(mine + 0x138);
    {
        static int ab = -1, was = -1;
        if (ab < 0) { const char *e = getenv("H2_BOT_AB"); ab = e ? *e - '0' : 0; if (ab != 1 && ab != 2) ab = 0; }
        {
            static int av = -1;
            if (av < 0) { const char *e = getenv("H2_BOT_ABV"); av = e ? *e - '0' : 0; if (av != 1 && av != 2) av = 0; }
            s_newv = s_solo || (s_mp && (!av || my_team == av - 1));
        }
        s_newm = s_solo || (s_mp && (!ab || my_team == ab - 1)); s_newf = s_solo;      /* the rest of the campaign's fight rules did nothing for them in multiplayer (709 deaths counted: 374 with, 335 without) */
        if (s_mp && was != s_newm * 10 + my_team) { was = s_newm * 10 + my_team; bot_log("[BOT] fight fixes %s, team %d\n", s_newm ? "on" : "off", my_team); }
    }
    if (s_team) {
        int st = s_my_slot >= 0 ? tm_slot_team(s_my_slot) : -1, was = s_tm_my;
        s_tm_my = st >= 0 ? st : my_team;
        if (s_tm_my != was) {   /* 2026-12-20: CTF bots defended their own flag as "theirs" */
            uint32_t g = MEM32(0x4F54F0);
            bot_log("[BOT] team: I am on team %d (slot %d says %d, my body says %d, local player %08X)\n", s_tm_my, s_my_slot, st, my_team,
                    MY_PLAYER(g));
        }
    }
    /* where the weapon points: the unit's aim vector (+0x15C). The camera looks about 5 degrees higher (the
     * reticle sits below the screen's centre), so steering the camera onto a target shot under it. */
    {
        V3 aim = v3_at(mine + 0x15C);
        float n = aim.x * aim.x + aim.y * aim.y + aim.z * aim.z;
        if (n > 0.9f && n < 1.1f) fwd = aim;
    }
    yaw = atan2f(fwd.y, fwd.x);
    pitch = asinf(clampf(fwd.z, -1.0f, 1.0f));
    want_yaw = yaw; want_pitch = 0;

    /* a respawn or a teleport: the old trail is useless. After a gap with no unit (dead), or from a low body, it
     * was a death where it last stood: remember the spot */
    {
        static DWORD last_ok;
        static float last_body = 1.0f;
        if ((dist3d(me, last_me) > 5.0f || (s_solo && last_ok && now - last_ok > 2000 && dist3d(me, last_me) > 0.3f)) && !in_vehicle) {      /* solo: it comes back where it saved, however near that is */
            if (last_ok && (now - last_ok > 2000 || last_body < 0.3f) && (last_me.x != 0.0f || last_me.y != 0.0f) && (!s_mp || dm_died_once())) {
                s_run_deaths++; s_mem_deaths++;
                if (s_mp && last_ok - s_in_veh_t < 1500) { s_veh_deaths++; bot_log("[BOT] vehicles: died in a vehicle (%d kills, %d deaths in vehicles this match)\n", s_veh_kills, s_veh_deaths); }
                if (s_mp && s_cur_wk >= 0) {
                    s_wk_deaths[s_cur_wk]++;
                    bot_log("[BOT] weapons: died with the %s (%d kills, %d deaths with it this match)\n", wk_name(s_cur_wk),
                            s_wk_kills[s_cur_wk], s_wk_deaths[s_cur_wk]);
                }
                mem_spot(SPOT_DEATH, last_me);
                if (s_solo) { solo_death_log(now); solo_lesson(last_me, now); }
                if (s_mp) tm_result(0, last_me);
                if (s_mp) chal_died(last_ok, now);
            }
            s_trail_n = 0; s_crumb_n = 0; s_retreat = 0; s_hold_set = 0;
        }
        last_ok = now; last_body = MEMF(mine + 0xEC);
    }
    /* a fall: 2.5+ lower than 1.5 s ago, on foot, while the other player stayed up there: remember the edge */
    {
        static V3 hist[6];
        static DWORD hist_t[6];
        static int hn;
        static DWORD fell_t;
        int k, oldest = -1;
        if (!in_vehicle) {
            for (k = 0; k < 6; k++) if (hist_t[k] && now - hist_t[k] <= 1500 && (oldest < 0 || hist[k].z > hist[oldest].z)) oldest = k;
            if (oldest >= 0 && hist[oldest].z - me.z > 2.5f && dist2d(hist[oldest], me) < 6.0f && now - fell_t > 3000 &&
                leader && v3_at(leader + 0x64).z > me.z + 1.5f) {
                fell_t = now;
                s_run_falls++; s_mem_falls++;
                bot_log("[BOT] fell %.1f from %.1f %.1f %.1f\n", hist[oldest].z - me.z, hist[oldest].x, hist[oldest].y, hist[oldest].z);
                mem_spot(SPOT_FALL, hist[oldest]);
            }
            if (now - hist_t[hn ? hn - 1 : 5] >= 250) { hist[hn] = me; hist_t[hn] = now; hn = (hn + 1) % 6; }
        } else memset(hist_t, 0, sizeof hist_t);
    }
    if ((s_solo || s_mp) && !in_vehicle && ng_on()) {      /* alone nobody is left up there: off the scanned floor and 3.5 below where it stood */
        static V3 stood;
        static DWORD stood_t;
        if (ng_near(me, 0.8f, 0.3f) >= 0) { stood = me; stood_t = now; }
        else if (stood_t && now - stood_t < 4000 && stood.z - me.z > 3.5f && ng_near(me, 2.0f, 2.0f) < 0) {
            bot_log("[BOT] fell off at %.1f %.1f %.1f: remembered\n", stood.x, stood.y, stood.z);
            s_run_falls++; s_mem_falls++;
            mem_spot(SPOT_FALL, stood); stood_t = 0;
        }
    }
    last_me = me;
    {
        static float fall_z;
        static DWORD fall_t, falling_t;
        if (now - fall_t >= 60) { if (s_mp && now - fall_t < 400 && (fall_z - me.z) * 1000.0f > 2.6f * (float)(now - fall_t)) falling_t = now; fall_z = me.z; fall_t = now; }
        if (in_vehicle || now - s_key_t <= 1000) s_nav_prev_me = -1;
        else if (!falling_t || now - falling_t > 150) nav_learn(&s_nav_prev_me, me);
    }
    if (s_mp && !in_vehicle) ng_lift_watch(me, now);

    if (leader) {
        lead = v3_at(leader + (MEM32(leader + 0x14) != NONE_IDX ? 0x30 : 0x64));   /* seated: +0x64 is relative to the seat */
        lead_vehicle = MEM32(leader + 0x14);
        if (lead_vehicle != NONE_IDX && (!object_ptr(lead_vehicle) || (int16_t)MEM16(leader + 0x1FC) < 0)) lead_vehicle = NONE_IDX;
        if (lead_vehicle != NONE_IDX) lead_vehicle = root_vehicle(lead_vehicle);   /* on a Warthog's gun: the Warthog */
        /* a turret is a vehicle that never moves: only a vehicle that has driven off is one to get in */
        /* ...or one they have sat in for 2.5 s (waiting for the bot). One where three tries got it no seat (a
         * turret, a Ghost) is left alone until the leader is in another one. */
        if (lead_vehicle != NONE_IDX) {
            static uint32_t seen_vehicle = NONE_IDX;
            static V3 start;
            static DWORD since;
            V3 vp = v3_at(object_ptr(lead_vehicle) + 0x64);
            uint32_t vtag = MEM32(object_ptr(lead_vehicle));
            int k, noseat = 0;
            for (k = 0; k < s_noseat_n; k++) if (s_noseat_tag[k] == vtag) noseat = 1;
            if (lead_vehicle != seen_vehicle) {
                seen_vehicle = lead_vehicle; start = vp; since = now; s_board_tries = 0;
                if (noseat) bot_log("[BOT] the other player took a one-seat vehicle: carrying on without them\n");
            }
            if (noseat && !s_board_now) lead_vehicle = NONE_IDX;
            else if (dist2d(vp, start) < 2.0f && now - since < 2500 && !s_board_now) lead_vehicle = NONE_IDX;
            else if (s_board_tries >= 3 && !s_board_now) {
                if (s_board_tries == 3 && s_board_veh == lead_vehicle) { vside_note(s_board_tag, s_board_job, s_board_side, 0); s_board_veh = NONE_IDX; }
                if (s_board_tries == 3 && vehicle_others(lead_vehicle, leader_idx) > 0) {
                    bot_log("[BOT] could not get in with someone else aboard: not marking that kind as one-seat\n");
                    s_board_tries = 4;
                }
                if (s_board_tries == 3 && s_noseat_n < 8) { s_noseat_tag[s_noseat_n++] = vtag; s_board_tries = 4; }
                lead_vehicle = NONE_IDX;
            }
        }
        if (MEM32(leader + 0x14) == NONE_IDX) s_board_now = 0;           /* out of the vehicle: the key is used up */
        if (dist3d(lead, last_lead) > 5.0f) s_trail_n = 0;
        last_lead = lead;
        if (lead_vehicle == NONE_IDX) trail_add(lead);
        if (MEM32(leader + 0x14) == NONE_IDX) nav_learn(&s_nav_prev_lead, lead); else s_nav_prev_lead = -1;
        dl = dist3d(me, lead);
        if (!s_leading && s_mode != BOT_LEAD && !s_mp) prog_track(lead, MEM32(leader + 0x14) != NONE_IDX, now);
        lead_check(me, lead, leader, MEM32(leader + 0x14) != NONE_IDX, now);
        if (s_leading || s_mode == BOT_LEAD) lead_vehicle = NONE_IDX;   /* leading: no boarding their vehicle */
    } else lead_stop("the other player is down: holding until they are back", now);
    if (s_mode != BOT_AUTO) lead_stop("order changed", now);
    if (s_mode == BOT_LEAD && !s_mp) prog_track(me, in_vehicle, now);   /* lead: its own path is the way forward (campaign only) */
    if (mode == BOT_HOLD && !s_hold_set) { s_hold_pos = me; s_hold_set = 1; }
    if (mode == BOT_REGROUP && leader && dl < 2.5f) set_order(BOT_FOLLOW, "regrouped");

    /* enemies: up to LOS_MAX nearest; the game thread tests which ones it can see */
    {
        float range = SET(S_RANGE) * (in_vehicle ? SET(S_GUNR) : 1.0f);
        if (mode == BOT_DEFEND) range = range < 12 ? range : 12;
        if (mode == BOT_REGROUP) range = 5;
        n_en = find_enemies(eye, my_team, range, en, LOS_MAX);
        int tiny = s_solo && !in_vehicle ? tiny_find(eye, 5.5f) : 0;
        EnterCriticalSection(&s_los_cs);
        for (i = 0; i < n_en; i++) { s_ask[i].unit = en[i].unit; s_ask[i].at = en[i].at; }
        s_ask_n = n_en;
        if (leader) { s_ask[s_ask_n].unit = leader_idx; s_ask[s_ask_n].at = v3_at(leader + 0x30); s_ask_n++; }
        else if (tiny && s_ask_n < LOS_SLOTS) { s_ask[s_ask_n].unit = s_tiny_e.unit; s_ask[s_ask_n].at = s_tiny_e.at; s_ask_n++; }
        else if (DMK && s_wlook_idx != NONE_IDX && s_ask_n < LOS_SLOTS) { s_ask[s_ask_n].unit = s_wlook_idx; s_ask[s_ask_n].at = s_wlook_at; s_ask_n++; }
        s_ask_from = eye; s_ask_self = in_vehicle ? vehicle : mine_idx; s_ask_t = now;
        LeaveCriticalSection(&s_los_cs);
        for (i = 0; i < n_en; i++) {
            en[i].los = los_of(en[i].unit, now);
            if (s_newf && en[i].los == 0 && en[i].d < 1.1f) en[i].los = 1;      /* pressed against it: the ray starts inside its body and finds nothing (an elite clubbed the bot for 3 s, "not in view") */
        }
        if (s_mp) {   /* deathmatch: the scoreboard, and only the players it can know about (see dm_aware) */
            static float psh = 1.0f;
            float sh = MEMF(mine + 0xF0);
            dm_scores(mine_idx, now);
            n_en = dm_aware(en, n_en, eye, fwd, now);
            tm_tick(me, mine_idx, now - s_tgt_slot_t < 1000 ? s_tgt_slot : -1, sh, now);
            ob_load(); ob_scan(mine_idx, now); ob_learn(me, now);
            if (sh < psh - 0.05f) s_hunted_t = now;                     /* shot at */
            psh = sh;
            for (i = 0; i < n_en; i++)
                if (en[i].slot >= 0 && (en[i].d < 12.0f || (en[i].los == 1 && en[i].d < 20.0f)) && now - s_dk[en[i].slot].known_t < 300)
                    s_hunted_t = now;   /* 2026-12-07 auto142: anything on the tracker within 20 had Captain moving every 4 s */
        }
        if (s_mode == BOT_LEAD && !in_vehicle) {   /* enemy entrances: first sighting of each unit */
            static uint32_t seen[96];
            static int seen_i;
            for (i = 0; i < n_en; i++) {
                int k;
                if (en[i].los != 1) continue;
                for (k = 0; k < 96 && seen[k] != en[i].unit; k++) {}
                if (k < 96) continue;
                seen[seen_i] = en[i].unit; seen_i = (seen_i + 1) % 96;
                if (en[i].d > 6.0f) entr_seen(en[i].at, now);
            }
        }
        /* target: the nearest one it can see (the current one gets a 2.5-unit bonus), or while the answer is not in
         * yet the nearest close one; catching up with the leader only close ones count */
        {
            float best = 1e9f, cap = (mode == BOT_FOLLOW && dl > (s_mode == BOT_AUTO ? SET(S_TETHER) : 4.0f)) ? SET(S_CATCHUP) : 1e9f;
            s_ign_me = eye;
            int big = 0;      /* an elite or worse beside him: nothing else is worth looking at (the tower on Delta Halo, 2026-12-28: a jackal nobody had tested, 9 off and above, took the aim and changed the weapon with an Honor Guard at 1.5) */
            if (s_solo && !in_vehicle) {
                static uint32_t bu = NONE_IDX; static DWORD bt;
                for (i = 0; i < n_en; i++) {
                    int k = enemy_kind(en[i].obj);
                    if (en[i].d > 4.5f || fabsf(en[i].at.z - eye.z) > 1.8f || !(k == EK_ELITE || k == EK_SWORD || k == EK_BRUTE)) continue;
                    if (en[i].los == 1 && (bu != en[i].unit || now - bt > 200)) { bu = en[i].unit; bt = now; }
                    else if (en[i].los == 0 && bu == en[i].unit && now - bt < 1200 && en[i].d < 2.2f) en[i].los = 1;
                    if (en[i].los == 1) big = 1;
                }
            }
            for (i = 0; i < n_en; i++) {
                float d = en[i].d - (en[i].unit == s_target_obj ? (s_solo && now - s_target_since < 1200 ? 8.0f : s_maus_hunt && now - s_maus_hunt < 300 ? 9.0f : 2.5f) : 0) - (s_solo && en[i].d < 2.5f ? 8.0f : 0) - (s_solo && s_newf ? weak_bonus(&en[i]) : 0.0f) - (s_rush_on && now - s_rush_on < 300 && en[i].unit == s_rush_unit ? 60.0f : 0) - ek_bonus(enemy_kind(en[i].obj), en[i].d) -
                          (DMK ? dm_bonus(&en[i], eye, now) : 0.0f);
                if (en[i].d > cap) continue;
                if (s_solo && !s_heavy && on_dropship(en[i].obj)) continue;
                if (en[i].los == 0 || (target_ignored(en[i].unit, now) && !(s_solo && en[i].d < 3.5f))) {      /* one that comes up to him is never left alone (Cairo's hangar, 2026-12-28: an elite clubbed him to death unanswered) */
                    if (!hidden || (s_mp && en[i].d - dm_bonus(&en[i], eye, now) < hidden->d - dm_bonus(hidden, eye, now))) hidden = &en[i];
                    continue;
                }
                if (en[i].los < 0 && (en[i].d > 12.0f || (big && en[i].d > 4.5f))) continue;
                /* in a vehicle: targets over 35 degrees up only if this kind of vehicle has hurt such ones (learned:
                 * a Ghost's guns barely tilt up; 2026-12-05 Captain shot the sky). On foot: no limit. */
                if (in_vehicle && en[i].at.z - eye.z > 2.0f && atan2f(en[i].at.z - eye.z, dist2d(en[i].at, eye)) > 0.6f) {
                    VSide *hv = vside_get(MEM32(object_ptr(vehicle)), 4, 0);
                    if (hv && hv->fail[0] >= 2 && hv->fail[0] > hv->ok[0] * 2) continue;
                }
                if (d < best) { best = d; target = &en[i]; }
            }
        }
        if (tiny && (!leader || s_solo)) {      /* the little ones, when nothing worse is as near */
            s_tiny_e.los = los_of(s_tiny_e.unit, now);
            if (s_tiny_e.los == 0 && s_tiny_e.d < 1.5f) s_tiny_e.los = 1;
            if (s_tiny_e.los != 0 && (!target || target->los != 1 || target->d > 7.0f || (s_tiny_e.d < 2.5f && target->d > 3.5f))) {
                static DWORD said;
                target = &s_tiny_e;
                if (now - said > 5000) { said = now; bot_log("[BOT] fight: %d infection forms, the nearest %.1f away (sight %d)\n", tiny, s_tiny_e.d, s_tiny_e.los); }
            }
        }
    }
    if ((target ? target->unit : NONE_IDX) != s_target_obj) {
        if (target) bot_log("[BOT] target %08X (%s) at %.1f, %+.1f up%s\n", target->unit, s_ek_names[enemy_kind(target->obj)], target->d, target->at.z - eye.z, target->los == 1 ? "" : " (not tested yet)");
        if (target && !in_vehicle) mem_spot(SPOT_ENEMY, target->at);   /* where enemies show up on this map */
#ifdef H2_BOT_REMOTE
        {   /* not again for one that was out of sight for a moment only */
            static uint32_t ru; static DWORD rt;
            if (target && s_mp && (target->unit != ru || now - rt > 1500)) s_react_until = now + (DWORD)sk_react();
            if (target) { ru = target->unit; rt = now; }
        }
#else
        if (target && s_mp) s_react_until = now + (DWORD)sk_react();     /* a new target: no shot before it reacts */
#endif
        s_target_obj = target ? target->unit : NONE_IDX; s_target_since = now;
    }
    if (target && target->slot >= 0) { s_tgt_slot = target->slot; s_tgt_slot_t = now; }
    if (s_mp && s_vh_humans) {   /* where humans are seen (it sees them: fair) */
        static DWORD hs_t;
        if (now - hs_t > 4000) {
            hs_t = now;
            for (i = 0; i < n_en; i++) if (en[i].slot >= 0 && en[i].los == 1 && dm_human(en[i].slot)) mem_spot(SPOT_HSEEN, en[i].at);
        }
    }
    if (target) s_visible_t = now;
    if (s_solo) for (s_crowd = i = 0; i < n_en; i++) if (en[i].los == 1 && en[i].d < 16.0f) s_crowd++;
    if (s_solo) for (i = 0; i < n_en; i++) {
        int k, o = 0; DWORD ms = GetTickCount();
        if (en[i].los != 1) continue;
        for (k = 0; k < 12; k++) { if (s_foe_seen[k].u == en[i].unit) { o = k; break; } if (s_foe_seen[k].t < s_foe_seen[o].t) o = k; }
        s_foe_seen[o].u = en[i].unit; s_foe_seen[o].at = en[i].at; s_foe_seen[o].t = ms;
    }
    /* deathmatch: a hidden enemy it can't get at. 2026-12-07 a test PC, Ivory Tower: the four bots paired up 3.3 apart on
     * two sides of a wall, each attacking the other (hidden, closer than the attack distance: no walk) and stood
     * there 2.5 hours. Still for 10 s with no enemy in view: that hidden one is ignored 20 s and it roams. */
    if (DMK) {
        static V3 dm_pos;
        static DWORD dm_t, hid_ign_until;
        static uint32_t hid_ign = 0xFFFFFFFFu;
        static DWORD hid_all;      /* campaign: every one behind a wall or not tested yet, for a while (a drone behind a wall flickered in as "not tested" and kept him standing 90 s, and three hours the night before) */
        if ((target && !(s_solo && target->los != 1 && target->d > 4.0f)) || in_vehicle || (s_solo && (now - s_ride_t < 1000 || now - s_press_t < 1500)) || dist2d(me, dm_pos) > 2.0f) { dm_pos = me; dm_t = now; }
        else if (now - dm_t > 10000) {
            int fresh = hidden && !(hidden->unit == hid_ign && now < hid_ign_until);
            bot_log("[BOT] stood still 10 s at %.1f %.1f %.1f with no enemy in view%s: roaming\n", me.x, me.y, me.z,
                    fresh ? " (a hidden one near: ignoring it 20 s)" : "");
            if (fresh) { hid_ign = hidden->unit; hid_ign_until = now + 20000; }
            dm_pos = me; dm_t = now; s_far_goal = -1; s_far_t = 0;
            if (s_solo && (hidden || target)) hid_all = now;
        }
        if (s_solo && hid_all && now - hid_all < 20000) {
            if (hidden && hidden->d > 3.0f) hidden = NULL;
            if (target && target->los != 1 && target->d > 4.0f) target = NULL;
        }
        if (s_solo && s_noway_t && now - s_noway_t < 500 && hidden && hidden->unit == s_noway_unit && now >= hid_ign_until) {
            hid_ign = s_noway_unit; hid_ign_until = now + 20000; s_noway_t = 0;
            bot_log("[BOT] a hidden one %.1f away with no way to it: on with the level for 20 s\n", hidden->d);
        }
        if (hidden && hidden->unit == hid_ign && now < hid_ign_until) hidden = NULL;
        s_dm_ign = now < hid_ign_until ? hid_ign : 0xFFFFFFFFu;
    } else s_dm_ign = 0xFFFFFFFFu;
    {
        /* surrounded / a pack of weak ones close by (aggressive) */
        int k, nn = 0, weak_n = 0, wide = 0, was = s_swarm;
        float a0 = 0;
        for (k = 0; k < n_en; k++) {
            int ek;
            float a;
            if (en[k].los != 1 || en[k].d > 15.0f) continue;
            ek = enemy_kind(en[k].obj);
            if (ek == EK_GRUNT || ek == EK_JACKAL || ek == EK_DRONE) weak_n++;
            a = atan2f(en[k].at.y - me.y, en[k].at.x - me.x);
            if (nn == 0) a0 = a;
            else { float da = fabsf(a - a0); if (da > 3.14159f) da = 6.28318f - da; if (da > 1.6f) wide = 1; }
            nn++;
        }
        s_swarm = !in_vehicle && (nn >= 3 || (nn >= 2 && wide));
        s_swarm_n = nn;
        s_weak_pack = !in_vehicle && nn >= 1 && weak_n == nn;
        if (s_swarm && !was && AGGR)
            bot_log("[BOT] surrounded: %d enemies within 15 (%d weak ones)%s\n", nn, weak_n, wide ? ", on different sides" : "");
    }
    board_check(in_vehicle, en, n_en, now);

    /* ---- auto: pick what to do from the situation; a choice holds 1.5 s unless the leader gets far ----
     *   leader in a vehicle        -> follow (the vehicle code boards it)
     *   leader beyond the tether   -> follow (catch up, only close enemies count)
     *   enemies, leader's shields low and leader 3+ away -> defend (go to them, fight what comes near)
     *   enemies, own shields good  -> attack (close in, but only on enemies within the tether of the leader)
     *   enemies, own shields low   -> stand and fight (cover takes over under cover_shield)
     *   no enemies                 -> follow, a little farther back so it does not crowd */
    s_tether_now = SET(S_TETHER);
    if (leader && lead_vehicle == NONE_IDX && MEM32(leader + 0x14) != NONE_IDX && !in_vehicle)
        s_tether_now *= 3.0f;                       /* they ride what it cannot: fight on along the way */
    if (s_mode == BOT_AUTO) {
        Enemy *threat = target ? target : s_solo && now - s_visible_t > 4000 ? NULL : hidden;     /* alone: not waiting for one out of sight, the level goes on */
        float shield = MEMF(mine + 0xF0), lshield = leader ? MEMF(leader + 0xF0) : 1.0f;
        int sub, why;
        static const char *whys[] = { "no enemies: following", "the other player is far: catching up",
                                      "the other player's shields are low: guarding them", "shields good: pushing",
                                      "shields low: holding ground", "in a vehicle", "on my own: holding here",
                                      "an enemy is busy with the other player: flanking it",
                                      "an enemy's shields are down: going for it",
                                      "can't walk straight to the enemy (wall): sticking with the other player",
                                      "speedrun: staying with the other player, shooting on the move",
                                      "aggressive: surrounded or weak ones (grunts, jackals): charging" };
        int busy = 0, weak = 0;
        /* busy: the target's aim (+0x15C) points at the other player (within ~17 degrees) and well away from the
         * bot; weak: its shields are down (a suppressed Elite) and it is in reach */
        if (threat && threat->los != 0 && leader && SET(S_FLANK) != 0 && !in_vehicle && threat->d < 20.0f) {
            V3 ea = v3_at(threat->obj + 0x15C);
            float dlx = lead.x - threat->at.x, dly = lead.y - threat->at.y, dlz = lead.z - threat->at.z;
            float dbx = me.x - threat->at.x, dby = me.y - threat->at.y, dbz = me.z - threat->at.z;
            float nl_ = sqrtf(dlx * dlx + dly * dly + dlz * dlz), nb = sqrtf(dbx * dbx + dby * dby + dbz * dbz);
            float na = sqrtf(ea.x * ea.x + ea.y * ea.y + ea.z * ea.z);
            if (nl_ > 0.5f && nb > 0.5f && na > 0.9f && na < 1.1f) {
                float cl = (ea.x * dlx + ea.y * dly + ea.z * dlz) / (na * nl_);
                float cb = (ea.x * dbx + ea.y * dby + ea.z * dbz) / (na * nb);
                busy = cl > 0.955f && cb < 0.85f;
            }
            {
                float es = MEMF(threat->obj + 0xF0);
                weak = es <= 0.05f && MEMF(threat->obj + 0xEC) > 0.0f && threat->d < 12.0f && dist2d(threat->at, lead) < s_tether_now;
            }
        }
        if (busy && threat->unit != s_flank_unit) {
            /* go round on the side the bot is already on, so it never crosses the leader's line of fire */
            float dx = threat->at.x - lead.x, dy = threat->at.y - lead.y;
            s_flank_sign = (dx * (me.y - lead.y) - dy * (me.x - lead.x)) >= 0.0f ? 1.0f : -1.0f;
            s_flank_unit = threat->unit; s_flank_t = now;
        }
        s_flank = busy && now - s_flank_t < 12000;
        if (!leader) {
            /* alone: the other player respawns next to it, so stay alive and stay put. Push only a close enemy
             * with full-ish shields; otherwise stand and fight from here. */
            if (AGGR && threat && ((s_solo && s_dash) || s_swarm || s_weak_pack || (threat->d < 20.0f && shield > 0.4f))) {
                sub = BOT_ATTACK; why = (s_swarm || s_weak_pack) ? 11 : 3;
            } else {
                sub = threat && threat->d < SET(S_ATTACK) + 2.0f && shield > 0.8f ? BOT_ATTACK : BOT_AUTO; why = 6;
            }
        }
        else if (lead_vehicle != NONE_IDX || in_vehicle) { sub = BOT_FOLLOW; why = 5; }
        else if (dl > s_tether_now && !s_leading) { sub = BOT_FOLLOW; why = 1; }
        else if (SET(S_SPEED) != 0 && threat && shield < (AGGR ? 0.25f : SET(S_PUSH)) && !(AGGR && (s_swarm || s_weak_pack))) { sub = BOT_AUTO; why = 4; }
        else if (SET(S_SPEED) != 0 && threat && threat->d > ATTACK_DIST) { sub = BOT_FOLLOW; why = 10; }
        else if (busy && shield >= 0.25f) { sub = BOT_ATTACK; why = 7; }
        else if (weak && shield >= 0.25f) { sub = BOT_ATTACK; why = 8; }
        else if (threat && lshield < SET(S_GUARD) && dl > 3.0f && !s_leading) { sub = BOT_DEFEND; why = 2; }
        else if (AGGR && threat && (s_swarm || s_weak_pack) && shield >= 0.1f) { sub = BOT_ATTACK; why = 11; }
        else if (threat && shield >= (AGGR ? 0.25f : SET(S_PUSH) + (s_mem_on ? s_adapt_push + (mem_danger(me) ? 0.2f : 0.0f) : 0.0f))) { sub = BOT_ATTACK; why = 3; }
        else if (threat) { sub = BOT_AUTO; why = 4; }
        else if (s_auto_sub != BOT_FOLLOW && now - s_threat_seen_t < 3000) { sub = s_auto_sub; why = -1; }   /* lost sight a moment ago: keep at it */
        else { sub = BOT_FOLLOW; why = 0; }
        if (threat) s_threat_seen_t = now;
        /* a straight line to the enemy (or the flank point) runs into a wall: no pathing for that, so go the way the
         * other player went instead (the trail is walkable) and fight from beside them */
        if (sub == BOT_ATTACK && now < s_noapproach_until && leader && !(threat && nav_reachable(me, threat->at, now))) {
            sub = BOT_FOLLOW; why = 9;
        }
        if (why >= 7 && s_auto_sub == BOT_ATTACK && sub == BOT_ATTACK) {
            static int last_why;
            if (why != last_why && now - s_auto_t > 1500) { bot_log("[BOT] auto: %s\n", whys[why]); s_auto_t = now; }
            last_why = why;
        }
        if (sub != s_auto_sub && (now - s_auto_t > 1500 || why == 1 || why == 5 || why == 9)) {
            bot_log("[BOT] auto: %s\n", whys[why]);
            s_auto_sub = sub; s_auto_t = now;
        }
        mode = s_auto_sub;
    }
    if (s_mode == BOT_LEAD) {
        Enemy *threat = target ? target : hidden;
        float shield = MEMF(mine + 0xF0);
        /* only an enemy it can see holds the way forward up (2026-12-05: hidden ones behind walls kept it exploring
         * the same heading for minutes) */
        int fighting = target != NULL || now - s_threat_seen_t < 4000;
        if (s_solo && !target && hidden && (hidden->d > 12.0f || hidden->unit == s_dm_ign)) threat = NULL;   /* behind walls, rooms away: go on */
        int with_me = leader && in_vehicle && MEM32(leader + 0x14) != NONE_IDX && root_vehicle(MEM32(leader + 0x14)) == root_vehicle(vehicle);
        if (target) s_threat_seen_t = now;
        cap_have = cap_goal(me, in_vehicle, fighting, now, &cap_g, &cap_drive);
        s_fly_on = 0;
        if (s_solo && s_mode == BOT_LEAD) {
            fly_watch(me, now);
            if (in_vehicle && vehicle != NONE_IDX && is_flyer(object_ptr(vehicle)) && s_fly_k >= 0) {
                s_fly_veh = vehicle; s_my_sh = shield; s_my_body = MEMF(mine + 0xEC);
                { int fw = fly_way(v3_at(object_ptr(vehicle) + 0x64), now, &cap_g); s_fly_on = fw == 3 ? 3 : fw ? 1 : 2; }
                if (s_fly_on != 2) cap_have = 1;
            }
        }
        /* the other player far behind: wait (45 s at most) */
        if (!s_cap_waiting && leader && !with_me && dl > (in_vehicle ? 60.0f : 35.0f)) {
            s_cap_waiting = 1; s_cap_wait_t = now;
            bot_log("[BOT] lead: the other player is %.0f behind: waiting\n", dl);
        } else if (s_cap_waiting && (!leader || with_me || dl < (in_vehicle ? 30.0f : 18.0f) || now - s_cap_wait_t > 45000)) {
            s_cap_waiting = 0;
            bot_log("[BOT] lead: %s: going on\n", now - s_cap_wait_t > 45000 ? "waited 45 s" : "the other player caught up");
        }
        /* just got in a vehicle and the other player is near on foot: give them 8 s to get on */
        if (in_vehicle && vehicle != s_cap_veh) { s_cap_veh = vehicle; s_cap_in_t = now; }
        if (!in_vehicle) s_cap_veh = NONE_IDX;
        cap_hold = s_cap_waiting || (in_vehicle && leader && !with_me && MEM32(leader + 0x14) == NONE_IDX && dl < 25.0f &&
                                     now - s_cap_in_t < 8000);
        if (!in_vehicle && SET(S_SPEED) != 0) {
            /* speedrun: keep going and shoot on the move; cover only once shields drop under push_shield, back
             * on the way at back_shield */
            static int hiding;
            /* aggressive: surrounded / weak ones: no hiding here (the cover block still takes it out at nearly no
             * shields when a known spot is there); otherwise hide at 0.25 and go on at BACK_SHIELD */
            float hide_at = AGGR ? ((s_swarm || s_weak_pack) ? 0.0f : 0.25f) : SET(S_PUSH);
            if (threat && shield < hide_at) { if (!hiding) bot_log("[BOT] speedrun: shields %.2f: cover until they're back\n", shield); hiding = 1; }
            else if (!threat || shield >= BACK_SHIELD || (AGGR && (s_swarm || s_weak_pack))) { if (hiding) bot_log("[BOT] speedrun: on the way again\n"); hiding = 0; }
            mode = hiding || cap_hold ? BOT_AUTO : BOT_LEAD;
        } else if (!in_vehicle) {
            int dmm = s_mp ? dm_mode(target, hidden, me, eye, shield, now) : -1;
            if (s_mp && s_ob_urgent && (s_ob_carry || !target || target->d > 5.0f)) mode = BOT_LEAD;   /* the objective: on the move, shooting */
            else if (dmm >= 0) mode = dmm;
            else if (AGGR && threat && threat->d < 30.0f && (s_swarm || s_weak_pack) && !(s_solo && shield < 0.4f)) mode = BOT_ATTACK;   /* charge through */
            else if (threat && (threat->d < 30.0f || (s_mp && !target)) && shield > (AGGR ? 0.25f : 0.5f)) mode = BOT_ATTACK;   /* slayer: hunt at any range */
            else if (threat && shield <= (AGGR ? 0.25f : 0.5f)) mode = BOT_AUTO;   /* stand and fight (cover takes over) */
            else if (cap_hold) mode = BOT_AUTO;
            else mode = BOT_LEAD;
        }
    }

    /* ---- a vehicle of its own: when the leader drives one it cannot get in (a Ghost, or 3 tries failed) or
     * when they are far, take an empty vehicle within 15 and drive after them ---- */
    {
        int leader_rides = leader && MEM32(leader + 0x14) != NONE_IDX;
        {
            static int checked;
            if (leader_rides && !checked) {
                int t = object_type(MEM32(leader + 0x14));
                checked = 1;
                if (t >= 0 && t != s_vehicle_type) { bot_log("[BOT] vehicles are object type %d (not %d)\n", t, s_vehicle_type); s_vehicle_type = t; }
            }
        }
        if (s_drive_idx != NONE_IDX && !in_vehicle && s_drive_idx == s_turret_left) {
            bot_log("[BOT] turret: off it\n");
            if (!(s_solo && now - s_deck_t < 3000)) pick_ban(s_drive_idx, now); s_drive_idx = NONE_IDX; s_drive_keep = 0; s_turret_left = NONE_IDX;
        }
        if (s_solo && drive_on()) {      /* thrown out of a Ghost that is still there (it tipped over at a crate): the same one again. The 30 s limit counted from the first time in, so it was banned and he walked on (2026-12-28) */
            static uint32_t rode = NONE_IDX; static DWORD rode_t;
            if (in_vehicle) { rode = vehicle; rode_t = now; }
            else if (rode != NONE_IDX) {
                uint32_t ro = object_ptr(rode);
                if (now - rode_t < 1500 && ro && !is_turret(ro) && MEM32(ro + 0x14) == NONE_IDX && !vehicle_taken(rode) && !(MEMF(ro + 0xEC) <= 0.0f && MEMF(ro + 0xF0) <= 0.0f && MEMF(ro + 0xEC) != 0.0f) && s_exit_until + 1500 < now && dist3d(me, v3_at(ro + 0x64)) < 12.0f) {
                    int over = vehicle_overturned(ro);
                    if (over) { s_flip_idx = rode; s_flip_t = now; s_flip_tries = 0; s_flip_try_t = 0; s_drive_idx = NONE_IDX; }
                    else { s_drive_idx = rode; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1; }
                    bot_log("[BOT] own vehicle: thrown out of it (%s, %.1f away): the same one again\n", over ? "on its side" : "upright", dist3d(me, v3_at(ro + 0x64)));
                    rode = NONE_IDX;
                } else if (now - rode_t > 1500) rode = NONE_IDX;
            }
        }
        if (s_drive_idx != NONE_IDX && !in_vehicle) {
            uint32_t dobj = object_ptr(s_drive_idx);
            int dm_fight = s_mp && dobj && target && target->d < 10.0f && dist2d(me, v3_at(dobj + 0x64)) > 6.0f;
            int dm_noway = 0;
            if (s_mp && dobj && s_drive_tries == 0) {
                /* deathmatch: it walks straight at the vehicle. 8 s without getting 1.5 closer: a wall or a drop is in
                 * the way from here (Waterworks: the lot below the base). Remembered for this match: from about here,
                 * not that vehicle spot (noway_add) */
                static uint32_t was = NONE_IDX;
                float dv = dist2d(me, v3_at(dobj + 0x64));
                if (was != s_drive_idx || now - s_drive_t < 300) { was = s_drive_idx; s_drive_from = me; s_drive_best_d = dv; s_drive_best_t = now; }   /* a new one (a turret, a steal) */
                if (dv < s_drive_best_d - 1.5f) { s_drive_best_d = dv; s_drive_best_t = now; }
                else if (now - s_drive_best_t > 8000) dm_noway = 1;
            }
            /* beside it, 9 s without a way to its door, and the try did not get it in: that vehicle there is given up for this match
             * (Zanzibar's Warthog at the wall: tried again all match long, 29 times stuck beside it) */
            int dm_nodoor = s_mp && dobj && s_drive_tries > 0 && s_nodoor_idx == s_drive_idx && now - s_nodoor_t > 2600 && now - s_nodoor_t < 8000;
            if (s_solo && dobj && is_turret(dobj) && (s_life_t > s_drive_t || (now - s_aboard_t < 1500 && now - s_deck_t > 1500))) {      /* an order from before he died, or he is down on the Scarab: dropped, the gun not banned */
                s_drive_idx = NONE_IDX; s_drive_keep = 0;
            } else
            if (!dobj || vehicle_taken(s_drive_idx) || now - s_drive_t > (vehicle_level() || s_mp ? 30000u : 15000u) || (s_drive_tries >= 4 && now - s_drive_try_t > 2500) || s_leading ||
                (leader && !leader_rides && dl < 8.0f && !s_drive_keep) || dm_fight || dm_noway || dm_nodoor) {
                bot_log("[BOT] own vehicle: %s\n", dm_nodoor ? "no way to its door from here: remembered for this match" : dm_fight ? "an enemy close: fighting on foot" :
                        dm_noway ? "no straight way there from here (8 s without getting closer): remembered for this match" : s_drive_tries >= 4 && now - s_drive_try_t > 2500 ? "could not get in (4 sides tried)" :
                        !dobj || vehicle_taken(s_drive_idx) ? "gone or taken" : leader && !leader_rides ? "not needed" : "took too long");
                if (dobj && s_drive_tries > 0 && !vehicle_taken(s_drive_idx)) vside_note(MEM32(dobj), 0, s_drive_side, 0);
                if (s_drive_tries >= 4 || now - s_drive_t > (vehicle_level() || s_mp ? 30000u : 15000u)) pick_ban(s_drive_idx, now);
                if (s_drive_tries >= 4 && dobj && !vehicle_taken(s_drive_idx)) vfail_note(s_drive_idx, now);
                if (dm_nodoor) { noway_add(me, v3_at(dobj + 0x64)); pick_ban(s_drive_idx, now); s_nodoor_idx = NONE_IDX; }
                if (dm_noway) { noway_add(s_drive_from, v3_at(dobj + 0x64)); pick_ban(s_drive_idx, now); }
                s_drive_idx = NONE_IDX; s_drive_keep = 0;
            }
        }
        /* Outskirts' first part is the old town on foot: the wreck in its courtyard took 83 tries and no seat */
        int crowd = 0;
        for (i = 0; i < n_en; i++) if (en[i].d < 28.0f) crowd++;
        int foot_part = s_solo && ((strstr(s_mem_map, "03a_oldmombasa") && g_h2_ng_bsp == 0) || (strstr(s_mem_map, "03b_newmombasa") && g_h2_ng_bsp == 1) /* the park: gardens and steps */ || (crowd >= 3 && !cliffs_out()) || (now - s_kit_t < 1000 && dist2d(me, s_kit_at) < 25.0f) || (target && target->d < (cliffs_out() ? 7.0f : 15.0f)) || (s_wedge_t && now - s_wedge_t < 600000 && dist3d(me, s_wedge_at) < 45.0f));
        int fly_here = s_solo && s_fly_k >= 0 && !(target && target->d < 5.0f) && fabsf(me.x - s_flights[s_fly_k].ledge.x) < 3.3f && fabsf(me.y - s_flights[s_fly_k].ledge.y) < 8.5f && fabsf(me.z - s_flights[s_fly_k].ledge.z) < 2.0f;
        if (s_solo && s_fly_k >= 0 && fly_journey() && !(target && target->d < 5.0f) && fabsf(me.x - 48.0f) < 9.0f && fabsf(me.y + 14.5f) < 7.0f && fabsf(me.z - 21.4f) < 2.0f) fly_here = 1;
        int tank_here = s_solo && now - s_tank_t < 1500 && dist2d(me, s_tank_at) < 14.0f && !(target && target->d < 5.0f);
        if (fly_here || tank_here || (s_solo && (flood_drive() || drive_on()) && !(target && target->d < 5.0f) && !(s_wedge_t && now - s_wedge_t < 30000))) foot_part = 0;
        if (s_mode == BOT_LEAD && s_drive_idx == NONE_IDX && !in_vehicle && !foot_part && (cap_drive || vehicle_level() || fly_here || tank_here) && SET(S_VEH) != 0 && !s_mp &&
            s_hijack_idx == NONE_IDX && s_flip_idx == NONE_IDX && now - s_drive_scan > 1000) {
            float d;
            uint32_t v;
            s_drive_scan = now;
            v = find_empty_vehicle(me, cliffs_out() && !target ? 45.0f : vehicle_level() ? SET(S_VEHR) : 25.0f, now, &d);
            if (v == NONE_IDX) {
                static DWORD why_t; static int why_n;
                if (why_n < 8 && now - why_t > 15000) { why_t = now; why_n++; vehicle_why(me, vehicle_level() ? SET(S_VEHR) : 25.0f, now); }
            }
            if (fly_here && v != NONE_IDX && !is_flyer(object_ptr(v))) v = NONE_IDX;
            if (tank_here && v != NONE_IDX && !(tag_name(MEM32(object_ptr(v))) && strstr(tag_name(MEM32(object_ptr(v))), "scorpion"))) v = NONE_IDX;
            if (v != NONE_IDX && s_solo && flood_drive() && ng_on()) {      /* only one he can walk straight to: not the ones behind the dam's walls */
                int a = ng_near(me, 1.0f, 1.5f), b = ng_near(v3_at(object_ptr(v) + 0x64), 2.5f, 1.8f);
                if (a < 0 || b < 0 || !ng_line(a, b)) { pick_ban(v, now); v = NONE_IDX; }
            }
            if (v != NONE_IDX) {
                s_drive_idx = v; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1;
                bot_log("[BOT] lead: %s: going for an empty vehicle %.1f away\n", cap_drive ? "the way on was driven" : "a vehicle level", d);
            }
        }
        /* multiplayer: an empty vehicle (Ghost, Warthog, Scorpion, Wraith, Spectre, Banshee) is worth a walk when no
         * enemy is close: how far comes from the guide and its record this match (guide_veh_range). Fixed turrets
         * are taken by the turret code below; a gun on a Warthog is part of the Warthog. Only empty vehicles it could
         * see standing on the map: no knowledge of players. */
        /* not on the way to a flag, ball or bomb: on foot it knows the way now, driving it got stuck (2026-12-24: Coagulation,
         * Containment, Waterworks: 20 to 45 driving stucks and hardly a flag taken in 4 minutes) */
        if (s_mp && !s_ob_carry && !(s_ob_urgent && ng_on()) && s_drive_idx == NONE_IDX && !in_vehicle && SET(S_VEH) != 0 && mode != BOT_HOLD && mode != BOT_OFF &&
            s_hijack_idx == NONE_IDX && s_flip_idx == NONE_IDX && MEMF(mine + 0xF0) > 0.5f && (!target || target->d > 20.0f) &&
            now - s_drive_scan > 1000) {
            float d, r = guide_veh_range(target != NULL);
            uint32_t v;
            s_drive_scan = now;
            v = find_empty_vehicle(me, r, now, &d);
            if (v != NONE_IDX && s_drive_dud && !is_flyer(object_ptr(v))) { pick_ban(v, now); v = NONE_IDX; }
            if (v != NONE_IDX && s_air_dud && is_flyer(object_ptr(v))) { pick_ban(v, now); v = NONE_IDX; }
            if (v != NONE_IDX && noway_has(me, v3_at(object_ptr(v) + 0x64))) { pick_ban(v, now); v = NONE_IDX; }   /* learned: no way there from here */
            if (v != NONE_IDX) {
                const char *vn = tag_name(MEM32(object_ptr(v))), *sl = vn ? strrchr(vn, '\\') : NULL;
                s_drive_idx = v; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1;
                s_drive_from = me; s_drive_best_d = d; s_drive_best_t = now;
                bot_log("[BOT] deathmatch: going for an empty %s %.1f away%s\n", sl ? sl + 1 : "vehicle", d, target ? " (an enemy far off)" : "");
            }
        }
        if (s_drive_idx == NONE_IDX && !in_vehicle && leader && !s_leading && SET(S_VEH) != 0 && (s_mode == BOT_AUTO || mode == BOT_FOLLOW) &&
            s_hijack_idx == NONE_IDX && s_flip_idx == NONE_IDX &&
            ((leader_rides && lead_vehicle == NONE_IDX && dl > 6.0f) || dl > 30.0f ||
             (SET(S_DRIVE) != 0 && lead_vehicle == NONE_IDX && !s_alone)) && now - s_drive_scan > 1000) {
            float d;
            uint32_t v;
            int keep = !(leader_rides && lead_vehicle == NONE_IDX && dl > 6.0f) && !(dl > 30.0f), vlev = vehicle_level();
            float vrange = vlev ? SET(S_VEHR) : SET(S_DRIVER);
            s_drive_scan = now;
            v = find_empty_vehicle(me, leader_rides ? (vlev ? vrange : 25.0f) : keep ? vrange : 15.0f, now, &d);
            /* "drive": not one farther from the leader than the tether (vehicle levels: than vehicle_range) */
            if (v != NONE_IDX && keep && leader && dist2d(v3_at(object_ptr(v) + 0x64), lead) > (vlev ? vrange : s_tether_now + 4.0f)) v = NONE_IDX;
            if (v != NONE_IDX) {
                s_drive_idx = v; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = keep;
                bot_log("[BOT] own vehicle: going for an empty one %.1f away (%s)\n", d,
                        leader_rides ? "the other player drives one I cannot ride" : !keep ? "the other player is far" : "a vehicle level: driving");
            }
        }
        /* ---- steal an enemy's vehicle: one an enemy sits in within hijack_range, about level with it, not too
         * far from the leader. Walk to its side and hold X (the game's board prompt). Given up after 3 tries or
         * 12 s; if the driver dies on the way it is an empty vehicle: take it as its own. ---- */
        if (s_solo && !in_vehicle && now - s_throne_scan > 250) {     /* Regret: his guards come back for ever, so straight to the throne */
            uint32_t size, hw, data, q;
            s_throne_scan = now;
            if (s_hijack_idx != NONE_IDX && is_throne(s_hijack_idx)) {
                if (MEMF(mine + 0xF0) <= 0.01f && dist3d(v3_at(object_ptr(s_hijack_idx) + 0x64), me) > 7.0f) { bot_log("[BOT] throne: hit hard on the way: cover first\n"); s_hijack_idx = NONE_IDX; s_dash = 0; }
            } else if (MEMF(mine + 0xF0) > 0.7f && s_hijack_idx == NONE_IDX && pool(0x4ECBD0, &size, &hw, &data))
                for (q = 0; q < hw; q++) {
                    uint32_t e = data + q * size, o, idx = q | (uint32_t)MEM16(e) << 16; V3 tp;
                    if (!MEM16(e) || MEM8(e + 3) != s_vehicle_type || !(o = MEM32(e + 8)) || !is_throne(idx) || !vehicle_taken(idx)) continue;
                    tp = v3_at(o + 0x64);
                    if (now - s_throne_said > 5000) { s_throne_said = now; bot_log("[BOT] throne: Regret at %.1f %.1f %.1f, %.1f away\n", tp.x, tp.y, tp.z, dist3d(tp, me)); }
                    if (dist3d(tp, me) > 40.0f || fabsf(tp.z - me.z) > 4.0f) continue;
                    s_hijack_idx = idx; s_hijack_t = now; s_hijack_tries = 0; s_hijack_try_t = 0; s_drive_idx = s_flip_idx = NONE_IDX; s_pick_idx = NONE_IDX;
                    bot_log("[BOT] throne: running for Regret, %.1f away\n", dist3d(tp, me));
                    break;
                }
        }
        if (s_solo && !in_vehicle && s_drive_idx == NONE_IDX && me.x > 145.0f && me.x < 190.0f && me.y > -30.0f && me.y < 25.0f && s_st_g == 0 && strstr(s_mem_map, "08b_")) {
            /* The Great Journey: the Elite gets out of his Wraith for the player. On foot and in Ghosts the control room's front was 50 deaths (2026-12-27) */
            uint32_t size, hw, data, q, best = NONE_IDX; float bd = 45.0f; static DWORD again;
            if (now - again > 1500 && pool(0x4ECBD0, &size, &hw, &data)) for (again = now, q = 0; q < hw; q++) {
                uint32_t e = data + q * size, o, ix = ((uint32_t)MEM16(e) << 16) | q; const char *n;
                if (!MEM16(e) || MEM8(e + 3) != 1 || !(o = MEM32(e + 8)) || !(n = tag_name(MEM32(o))) || !strstr(n, "wraith") || strstr(n, "turret") || vehicle_taken(ix)) continue;
                if (dist2d(v3_at(o + 0x64), me) < bd) { bd = dist2d(v3_at(o + 0x64), me); best = ix; }
            }
            if (best != NONE_IDX) { s_drive_idx = best; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1; s_hijack_idx = s_flip_idx = s_pick_idx = NONE_IDX; bot_log("[BOT] own vehicle: the Elite's Wraith is free, %.0f away\n", bd); }
        }
        if (s_hood_idx != NONE_IDX && now - s_hood_t > 5000) s_hood_idx = NONE_IDX;
        if (s_hood_idx != NONE_IDX && !in_vehicle) { s_drive_idx = s_hood_idx; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1; s_hijack_idx = s_flip_idx = s_pick_idx = NONE_IDX; s_turret_left = NONE_IDX; s_hood_idx = NONE_IDX; s_hood_off = now; bot_log("[BOT] boarded: off it, now for its driver's seat\n"); }
        if (in_vehicle || (s_hood_off && now - s_hood_off > 12000) || s_life_t > s_hood_off) s_hood_off = 0;
        if (s_hood_off) { s_push_t = 0; s_push_end = 0; s_dash = 1; }
        if (s_hijack_idx != NONE_IDX && is_throne(s_hijack_idx)) { s_push_t = 0; s_push_end = 0; s_dash = 1; }
        if (s_hijack_idx != NONE_IDX) {
            uint32_t ho = object_ptr(s_hijack_idx);
            if (in_vehicle && vehicle == s_hijack_idx) {
                bot_log("[BOT] hijack: got it, driving\n");
                s_drive_idx = s_hijack_idx; s_drive_t = now; s_drive_tries = 0; s_drive_keep = 1; s_hijack_idx = NONE_IDX;
            } else if (!ho || in_vehicle || (s_hijack_tries >= 3 && !is_throne(s_hijack_idx)) || now - s_hijack_t > (is_throne(s_hijack_idx) ? 30000u : 12000u) ||
                       (MEMF(ho + 0xEC) <= 0.0f && MEMF(ho + 0xF0) <= 0.0f && MEMF(ho + 0xEC) != 0.0f)) {
                bot_log("[BOT] hijack: %s\n", !ho ? "the vehicle is gone" : in_vehicle ? "I am in another vehicle" :
                        s_hijack_tries >= 3 ? "could not board it (3 tries)" : now - s_hijack_t > 12000 ? "took too long" : "it is wrecked");
                if (ho && !is_throne(s_hijack_idx)) pick_ban(s_hijack_idx, now);
                s_hijack_idx = NONE_IDX;
            } else if (!vehicle_taken(s_hijack_idx)) {
                bot_log("[BOT] hijack: the driver is out: taking it as my own\n");
                s_drive_idx = s_hijack_idx; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1;
                s_hijack_idx = NONE_IDX;
            }
        }
        if (s_solo && s_bunk_run && s_push_t && !in_vehicle) s_pick_idx = NONE_IDX;
        if (s_walk_out && s_push_t && !in_vehicle) s_hijack_idx = s_drive_idx = s_flip_idx = s_pick_idx = NONE_IDX;      /* only the way out counts now */
        /* the flag, ball or bomb in its hands: the game lets a carrier neither drive nor man a gun (2026-12-28 District: 4 tries on
         * a turret, 12 s on the way home): no vehicle, turret or steal, and one it was heading for is dropped */
        if (s_ob_carry && !in_vehicle && (s_hijack_idx != NONE_IDX || s_drive_idx != NONE_IDX || s_flip_idx != NONE_IDX)) {
            bot_log("[BOT] objectives: carrying: leaving the vehicle or gun it was heading for\n");
            s_hijack_idx = s_drive_idx = s_flip_idx = NONE_IDX; s_drive_keep = 0;
        }
        if (s_push_end && !in_vehicle && !((flood_drive() || cliffs_out()) && dist3d(me, s_push_at) > 14.0f)) s_hijack_idx = s_drive_idx = s_flip_idx = NONE_IDX;
        if (!s_push_end && !s_ob_carry && s_hijack_idx == NONE_IDX && s_drive_idx == NONE_IDX && s_flip_idx == NONE_IDX && !in_vehicle && SET(S_HIJACK) != 0 &&
            mode != BOT_HOLD && mode != BOT_OFF && MEMF(mine + 0xF0) > 0.4f && now - s_hijack_scan > 500) {
            float d;
            uint32_t v;
            s_hijack_scan = now;
            if (DMK) {
                /* multiplayer: only the vehicle of an enemy it knows about (seen, or heard), 8 or closer, not a fixed
                 * turret (no boarding those) */
                Enemy *he = target ? target : hidden;
                uint32_t hv = he ? MEM32(he->obj + 0x14) : NONE_IDX;
                v = NONE_IDX; d = 0;
                if (hv != NONE_IDX && !foot_zone(me) && he->d < 8.0f && (hv = root_vehicle(hv)) != NONE_IDX && object_type(hv) == s_vehicle_type &&
                    !is_turret(object_ptr(hv)) && enemy_kind(he->obj) != EK_GUNNER && !pick_banned(hv, now) && !(s_solo && !is_throne(hv) && ((s_dash && he->d > (s_push_hard ? 2.5f : 8.0f)) || (s_stand > 0 && he->d > 5.0f)))) { v = hv; d = he->d; }
            } else
            v = find_enemy_vehicle(me, my_team, SET(S_HIJACKR), now, &d);
            if (v != NONE_IDX && leader && dist2d(v3_at(object_ptr(v) + 0x64), lead) > s_tether_now + 6.0f) v = NONE_IDX;
            /* speedrun: a steal only when it is close and not half wrecked (2026-12-05 auto68: 19 tries, 8 too slow, 5
             * wrecked on the way, each one a stop under fire) */
            if (v != NONE_IDX && SET(S_SPEED) != 0 && (d > 8.0f || (MEMF(object_ptr(v) + 0xEC) > 0.0f && MEMF(object_ptr(v) + 0xEC) < 0.5f)))
                v = NONE_IDX;
            if (v != NONE_IDX && SET(S_SPEED) != 0 && SET(S_GOAL) != 0 && d > 5.0f) {
                V3 gp = v3(SET(S_GOALX), SET(S_GOALY), 0), vp = v3_at(object_ptr(v) + 0x64);
                if (dist2d(vp, gp) > dist2d(me, gp) - 2.0f) v = NONE_IDX;   /* behind or beside: not worth the detour */
            }
            if (v != NONE_IDX) {
                s_hijack_idx = v; s_hijack_t = now; s_hijack_tries = 0; s_hijack_try_t = 0;
                bot_log("[BOT] hijack: an enemy's vehicle %.1f away: stealing it\n", d);
            }
        }
        /* ---- a fixed turret: enemies 10-45 away, one within turret_range, near the leader, shields good ---- */
        {
            static DWORD turret_scan;
            Enemy *ne = target ? target : s_solo && now - s_deck_t < 1500 ? NULL : hidden;
            if (!s_push_end && !s_ob_carry && s_hijack_idx == NONE_IDX && s_drive_idx == NONE_IDX && s_flip_idx == NONE_IDX && !in_vehicle && SET(S_TURRETS) != 0 && !drive_on() &&
                ne && ne->d > (s_solo && now - s_deck_t < 1500 ? 4.5f : 10.0f) && ne->d < 45.0f && mode != BOT_HOLD && mode != BOT_OFF && MEMF(mine + 0xF0) > (s_solo && now - s_deck_t < 1500 ? 0.9f : 0.5f) &&
                now - turret_scan > 1000) {
                float d;
                uint32_t v;
                turret_scan = now;
                v = find_turret(me, SET(S_TURRETR), now, &d);
                if (v != NONE_IDX && leader && dist2d(v3_at(object_ptr(v) + 0x64), lead) > s_tether_now + 4.0f) v = NONE_IDX;
                if (v != NONE_IDX && s_solo && fabsf(v3_at(object_ptr(v) + 0x64).z - me.z) > 1.2f) v = NONE_IDX;      /* on a ledge over him (Outskirts' courtyard: 94 tries from under it) */
                if (v != NONE_IDX && s_mp) {
                    /* the guide: not when a sniper, rockets or a tank is in view; on Foundation ("Turrets are a trap")
                     * and the tight maps, only for an enemy 15-35 away (the open lane a turret covers) unless the spot
                     * has worked for it before */
                    const char *hv = target ? guide_heavy(target->obj) : NULL;
                    int sc = turret_score(v3_at(object_ptr(v) + 0x64));
                    if (hv) v = NONE_IDX;
                    else if (guide_map_in(s_guide_turret_trap) && sc < 2 && (ne->d < 15.0f || ne->d > 35.0f)) v = NONE_IDX;
                }
                if (v != NONE_IDX) {
                    s_drive_idx = v; s_drive_t = now; s_drive_tries = 0; s_drive_try_t = 0; s_drive_keep = 1;
                    bot_log("[BOT] turret: one %.1f away, enemy at %.1f: manning it (this spot so far %+d)\n", d, ne->d,
                            turret_score(v3_at(object_ptr(v) + 0x64)));
                }
            }
        }
    }

    /* ---- an overturned vehicle near by, the other player on foot and no fight: turn it back over (hold X beside
     * it). Done when it stands up; given up after 3 tries or 15 s. If holding X put the bot in it, it is its own
     * vehicle from then on (the driving code gets out again when the other player is close and on foot). ---- */
    if (s_flip_idx != NONE_IDX) {
        uint32_t fo = object_ptr(s_flip_idx);
        if (in_vehicle && vehicle == s_flip_idx) {
            bot_log("[BOT] flip: ended up in the vehicle: driving it\n");
            s_drive_idx = s_flip_idx; s_drive_t = now; s_drive_tries = 0; s_flip_idx = NONE_IDX;
        } else if (!fo || !vehicle_overturned(fo)) {
            bot_log("[BOT] flip: %s\n", fo ? "the vehicle is back on its wheels" : "the vehicle is gone");
            s_flip_idx = NONE_IDX;
        } else if (s_flip_tries >= 3 || now - s_flip_t > 15000 || vehicle_taken(s_flip_idx) || (target && !(s_solo && drive_on() && target->d > 6.0f)) || in_vehicle) {
            bot_log("[BOT] flip: %s\n", target ? "a fight started: later" : s_flip_tries >= 3 ? "could not turn it over (3 tries)" : "gave up");
            if (!target) pick_ban(s_flip_idx, now);
            s_flip_idx = NONE_IDX;
        }
    }
    if (s_flip_idx == NONE_IDX && !s_ob_carry && s_drive_idx == NONE_IDX && !in_vehicle && !target && n_en == 0 && SET(S_VEH) != 0 &&
        (!leader || MEM32(leader + 0x14) == NONE_IDX) && mode != BOT_HOLD && mode != BOT_OFF && now - s_flip_scan > 1000) {
        float d;
        uint32_t v;
        s_flip_scan = now;
        v = find_overturned_vehicle(me, 12.0f, now, &d);
        if (v != NONE_IDX) {
            s_flip_idx = v; s_flip_t = now; s_flip_tries = 0; s_flip_try_t = 0;
            bot_log("[BOT] flip: an overturned vehicle %.1f away: turning it back over\n", d);
        }
    }

    /* boarded the leader's vehicle: the side of the last try worked */
    if (s_board_veh != NONE_IDX) {
        if (in_vehicle && vehicle == s_board_veh) { vside_note(s_board_tag, s_board_job, s_board_side, 1); s_board_veh = NONE_IDX; }
        else if (!leader || MEM32(leader + 0x14) != s_board_veh) s_board_veh = NONE_IDX;
    }
    /* the bot drives and the other player is on the gun of the same vehicle */
    bus = 0; s_bus_try = 0;
    if (in_vehicle && leader && MEM32(leader + 0x14) != NONE_IDX && root_vehicle(MEM32(leader + 0x14)) == root_vehicle(vehicle) &&
        (int16_t)MEM16(leader + 0x1FC) >= 0) {
        uint32_t vo = object_ptr(vehicle);
        static int said = -1;
        int myseat = (int16_t)MEM16(mine + 0x1FC), lseat = (int16_t)MEM16(leader + 0x1FC), known = vseat_get(MEM32(vo), myseat);
        int other_seat = MEM32(leader + 0x14) != vehicle || lseat != myseat;
        static DWORD retry_after;
        int upright = MEMF(vo + 0x84) > 0.7f;   /* up vector z */   /* the gun is seat 0 of its own object */
        static uint32_t tveh = NONE_IDX; static DWORD still_since, try_until; static V3 still_p, try_p; static int geo_said;
        V3 vp = v3_at(vo + 0x64);
        /* 2026-12-05 auto84: a test made with the Warthog on its roof "learned" the driver's seat does not drive. A no
         * is never kept: only a seat that moved the vehicle is remembered. */
        if (known == 2) known = 0;
        if (known == 1) bus = other_seat;
        else bus = seat_role(leader, vo, NULL, NULL) == 2 && seat_role(mine, vo, NULL, NULL) == 1;
        if (tveh != vehicle) {
            float fl, ll, fm, lm;
            tveh = vehicle; still_p = vp; still_since = now; try_until = 0;
            seat_role(leader, vo, &fl, &ll); seat_role(mine, vo, &fm, &lm);
            if (geo_said < 12) { geo_said++; bot_log("[BOT] seats in %08X: mine %d (forward %.2f, left %.2f), the other player's %d in %08X (forward %.2f, left %.2f), learned %d\n",
                                                    MEM32(vo), myseat, fm, lm, lseat, MEM32(object_ptr(MEM32(leader + 0x14))), fl, ll, known); }
        }
        if (dist2d(vp, still_p) > 0.5f && !try_until) { still_p = vp; still_since = now; }
        /* not known, not driving, nobody moving it for 3 s: try the throttle */
        if (!bus && !known && !try_until && now - still_since > 3000 && myseat >= 0 && other_seat && upright && now > retry_after) {
            try_until = now + 2500; try_p = vp;
            bot_log("[BOT] seat %d of %08X: nobody drives, trying the throttle\n", myseat, MEM32(vo));
        }
        if (try_until) {
            if (dist2d(vp, try_p) > 1.0f) {
                vseat_set(MEM32(vo), myseat, 1); s_mem_dirty = 1; try_until = 0;
                bot_log("[BOT] memory: seat %d of %08X drives: driving for the other player\n", myseat, MEM32(vo));
            } else if (now > try_until) {
                try_until = 0; still_since = now; retry_after = now + 15000;
                bot_log("[BOT] seat %d of %08X: the throttle did not move it (a passenger seat, or stuck): trying again in 15 s\n", myseat, MEM32(vo));
            } else { bus = 1; s_bus_try = 1; }
        }
        if (bus != said) { if (said >= 0 || bus) bot_log(bus ? "[BOT] driving: the other player is on the gun\n" : "[BOT] not driving for the gunner any more\n"); said = bus; }
    }

    /* ---- movement by order ---- */
    if (s_flip_idx != NONE_IDX && !in_vehicle && object_ptr(s_flip_idx)) {
        V3 vp = v3_at(object_ptr(s_flip_idx) + 0x64);
        if (dist2d(me, vp) < 2.2f) {
            if (now > s_flip_try_t + 3000) {
                s_flip_try_t = now; s_board_until = now + 900; s_flip_tries++;
                bot_log("[BOT] flip: holding X beside it (try %d)\n", s_flip_tries);
            }
        } else {
            move.x = vp.x - me.x; move.y = vp.y - me.y; moving = 1;
            want_yaw = atan2f(move.y, move.x); facing_set = 1;
        }
        if (now < s_board_until) hold_x = 1;
    } else if (s_hijack_idx != NONE_IDX && !in_vehicle && object_ptr(s_hijack_idx)) {
        /* stealing: to the vehicle's side nearer the bot, X held when beside it (repeated every 2 s) */
        uint32_t ho = object_ptr(s_hijack_idx);
        V3 vp = v3_at(ho + 0x64), vf = v3_at(ho + 0x70), dest;
        float side = (me.x - vp.x) * -vf.y + (me.y - vp.y) * vf.x >= 0 ? 1.0f : -1.0f;
        dest.x = vp.x - vf.y * side * 1.3f; dest.y = vp.y + vf.x * side * 1.3f; dest.z = vp.z;
        int hull = s_mp && strstr(tag_name(MEM32(ho)), "wraith") != NULL;      /* a spot 1.3 beside a Wraith's middle lies inside its hull: right up against it instead (boards in 3 s, was 12 or more) */
        if (hull) {
            static V3 h_at; static DWORD h_t;
            dest = vp;
            if (dist2d(me, h_at) > 0.4f || now - h_t > 3000) { h_at = me; h_t = now; }
            else if (now - h_t > 700 && dist2d(me, vp) > 1.5f) { s_jump_until = now + 150; h_t = now; }
        }
        if (dist2d(me, vp) < (hull ? 3.6f : 2.6f)) {
            if (now > s_hijack_try_t + 2000) {
                s_hijack_try_t = now; s_board_until = now + 1500; s_hijack_tries++;
                bot_log("[BOT] hijack: holding X beside it (try %d)\n", s_hijack_tries);
            }
        }
        if (dist2d(me, dest) > 0.6f) {
            move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1;
            if (is_throne(s_hijack_idx) && dist2d(me, vp) > 3.0f) { V3 wp; if (nav_next(me, dest, now, &wp)) { move.x = wp.x - me.x; move.y = wp.y - me.y; } }
            if (!target) { want_yaw = atan2f(vp.y - me.y, vp.x - me.x); facing_set = 1; }
        }
        if (now < s_board_until) hold_x = 1;
    } else if (bus) {
        /* the other player is on the gun of the vehicle the bot drives: give them shots. An enemy farther than 22:
         * drive at it; nearer than 10: away; between: across its line (a strafing run). No enemy: along the
         * level's way forward (the points ahead of the nearest one), else stay. Steering is the camera. */
        uint32_t vo = object_ptr(vehicle);
        V3 vp = v3_at(vo + 0x64);
        Enemy *e = target ? target : hidden;
        float hy = yaw;
        s_drive_throttle = 0;
        if (SET(S_SPEED) != 0 && s_mode == BOT_LEAD && cap_have) e = NULL;   /* speedrun: the gunner shoots, the driver drives on */
        /* 2026-12-05 auto85 (Metropolis bridge): strafing runs across an enemy's line and swerves round old stuck
         * spots took the Warthog up the side walls. With the level's way forward known, the bot keeps to it and
         * slows down near enemies so the gunner can shoot. */
        int road = -1;
        static int road_said = -1;
        s_drive_noavoid = 0;
        if (!(s_mode == BOT_LEAD && cap_have) && s_prog_n) {
            int j = prog_near(vp, 0, s_prog_n - 1, 30.0f, 6.0f);
            if (j >= 0 && j + 4 < s_prog_n) road = j;
        }
        if ((road >= 0) != road_said) { road_said = road >= 0; bot_log(road_said ? "[BOT] driving the gunner along the road\n" : "[BOT] driving the gunner: no road here, going by the enemies\n"); }
        if (road >= 0) {
            V3 w = prog_v(road + 4);
            hy = atan2f(w.y - vp.y, w.x - vp.x);
            s_drive_throttle = fabsf(wrap(hy - yaw)) < 1.0f ? (e && dist2d(vp, e->at) < 30.0f ? 0.45f : 0.7f) : 0.35f;
            s_drive_noavoid = 1;
        } else if (e) {
            float to = atan2f(e->at.y - vp.y, e->at.x - vp.x), d = dist2d(vp, e->at);
            if (d > 22.0f) { hy = to; s_drive_throttle = 0.8f; }
            else if (d < 10.0f) { hy = to + BOT_PI; s_drive_throttle = 0.7f; }
            else { float a = wrap(yaw - to) >= 0 ? BOT_PI / 2 : -BOT_PI / 2; hy = to + a; s_drive_throttle = 0.6f; }
        } else if (s_mode == BOT_LEAD && cap_have) {
            hy = atan2f(cap_g.y - vp.y, cap_g.x - vp.x);
            s_drive_throttle = cap_hold ? 0.0f : fabsf(wrap(hy - yaw)) < 1.0f ? 0.8f : 0.35f;
        }
        s_last_drive_veh = vehicle; s_last_drive_tag = MEM32(vo); s_last_drive_t = now;
        if (board_flee(vp, s_last_drive_tag, en, n_en, now)) { hy = s_flee_yaw; s_drive_throttle = 1.0f; }
        if (drive_unstick(vp, yaw, &hy, &s_drive_throttle, now) == 2) s_drive_throttle = 0;   /* the gunner decides when to get out */
        s_drive_noavoid = 0;
        if (upside_exit(vo, now, &s_exit_until)) s_drive_throttle = 0;
        if (s_solo && fly_stay()) s_exit_until = 0;
        if (now < s_exit_until) hold_x = 1;
        if (s_bus_try) { hy = yaw; s_drive_throttle = 0.8f; }   /* the seat test: straight on */
        want_yaw = wrap(hy); want_pitch = 0; facing_set = 1;
    } else if (in_vehicle && vehicle == s_drive_idx && is_turret(object_ptr(vehicle))) {
        /* on a fixed turret: no throttle; the facing/fire code aims at targets. Off again (hold X) after 8 s with no
         * enemy, when the shields are low (the spot goes down as a bad one) or when the leader moves on. */
        static uint32_t on;
        static DWORD t_on, t_enemy, t_prev, engaged;
        V3 vp = v3_at(object_ptr(vehicle) + 0x64);
        float sh = MEMF(mine + 0xF0);
        const char *why = NULL;
        if (s_drive_tries > 0) { vside_note(MEM32(object_ptr(vehicle)), 0, s_drive_side, 1); s_drive_tries = 0; }
        int deck = s_solo && vp.x > 478.0f && vp.x < 490.0f && vp.y > 5.0f && vp.y < 13.0f && strstr(s_mem_map, "03b_newmombasa");      /* over the Scarab's deck: this gun is what clears it (144 rounds of rifle: none; 4 s of this: three) */
        if (on != vehicle || now - t_prev > (s_solo ? 3000u : 1000u)) { on = vehicle; t_on = t_enemy = t_prev = now; engaged = 0; }      /* also when it comes back to the same gun: the old times had it off again at once */
        if (target) { t_enemy = now; engaged += now - t_prev < 300 ? now - t_prev : 0; }
        t_prev = now;
        s_drive_throttle = 0;
        if (!target && leader) { want_yaw = atan2f(v3_at(leader + 0x70).y, v3_at(leader + 0x70).x); want_pitch = 0; facing_set = 1; }
        if (now - t_enemy > 8000) why = "no enemies for 8 s";
        else if (sh < 0.25f) why = "shields low: this spot is exposed";
        else if (leader && dl > s_tether_now + 8.0f) why = "the other player moved on";
        if (!why && DMK && !deck) {
            /* the guide: "hop off the second your shields break" (a spot that has worked for it, score 2+, earns a
             * little more: off at a quarter); "a short window, not a place to live": 25 s at most (12 on Foundation and
             * the tight maps, 10 s more on a good spot); a sniper, rockets or a tank in view: off */
            int sc = turret_score(vp), trap = guide_map_in(s_guide_turret_trap);
            DWORD most = (trap ? 12000u : 25000u) + (sc >= 2 ? 10000u : 0u);
            const char *hv = target ? guide_heavy(target->obj) : NULL;
            if (sc < 2 && sh < 0.5f) why = "shields broken (the guide: hop off, back on when they recharge)";
            else if (now - t_on > most) why = trap ? "a short stay on a map where turrets are a trap" : "a short window, not a place to live";
            else if (hv) why = !strcmp(hv, "a sniper") ? "a sniper in view" : !strcmp(hv, "rockets") ? "rockets in view" : "a tank in view";
        }
        /* Cairo Station walkthrough (2026-12-06): "don't stay on the turret too long or an Elite comes up behind
         * you": an enemy within 6 on this level, behind the gun's facing, gets it off to fight on foot */
        if (!why && !deck) {
            V3 fw = v3_at(mine + 0x70);
            int i;
            for (i = 0; i < n_en && !why; i++) {
                float dx = en[i].at.x - vp.x, dy = en[i].at.y - vp.y;
                if (dx * dx + dy * dy < 36.0f && fabsf(en[i].at.z - vp.z) < 3.0f && dx * fw.x + dy * fw.y < 0)
                    why = "an enemy closing in from behind";
            }
        }
        if (why && now > s_exit_until + 3000) {
            s_exit_until = now + 900; s_turret_left = vehicle; on = NONE_IDX;
            bot_log("[BOT] turret: getting off (%s; %.0f s on it, %.0f s shooting)\n", why, (now - t_on) / 1000.0f, engaged / 1000.0f);
            if (!deck && (sh < 0.25f || (s_mp && sh < 0.5f && engaged < 4000))) mem_spot(SPOT_TBAD, vp);   /* its own lesson: a spot that got it shot off fast */
            else if (engaged > 5000) mem_spot(SPOT_TGOOD, vp);
        }
        if (s_solo && fly_stay()) s_exit_until = 0;
        if (now < s_exit_until) hold_x = 1;
    } else if (in_vehicle && vehicle == s_drive_idx) {
        /* driving: the camera turns the vehicle, the left stick is the throttle. Head for the leader; aim and fire
         * at a target (the facing code below turns to it). Out again when the leader is on foot and close. */
        V3 vp = v3_at(object_ptr(vehicle) + 0x64);
        float d = leader ? dist2d(vp, lead) : 0, yerr0;
        int flyer = is_flyer(object_ptr(vehicle));
        static DWORD fly_said;
        static uint32_t fly_veh = NONE_IDX;
        static uint32_t tv_last = NONE_IDX;
        static V3 tv_p0;
        static DWORD tv_thr, tv_prev;
        if (flyer && fly_veh != vehicle) { fly_veh = vehicle; bot_log("[BOT] flying: in a Banshee (%08X): steering by where it looks, up and down too\n", vehicle); }
        if (s_drive_tries > 0) { vside_note(MEM32(object_ptr(vehicle)), 0, s_drive_side, 1); s_drive_tries = 0; }
        /* a vehicle that has not moved 0.3 after 3 s of forward throttle is a fixed turret: remember the kind and the spot */
        if (tv_last != vehicle) { tv_last = vehicle; tv_p0 = vp; tv_thr = 0; tv_prev = now; }
        nogun_alone = !(s_solo && tag_name(MEM32(object_ptr(vehicle))) && strstr(tag_name(MEM32(object_ptr(vehicle))), "ghost")) && seat_nogun(MEM32(object_ptr(vehicle)), seat_role(mine, object_ptr(vehicle), NULL, NULL)) &&
                      vehicle_others(vehicle, mine_idx) == 0;
        if (s_mp && !leader) {
            /* deathmatch: which seat drives, by the seat number (unit +0x1FC). 2026-12-08 two test PCs, Zanzibar:
             * a bot got on a Warthog's gun from the front, then the left, and sat there 10 s each time pressing the
             * throttle until the stuck check gave up ("drives" was already known for the kind, so the 3 s turret
             * check above was skipped). Only a seat that moved the vehicle is remembered (a no is never kept: a
             * Warthog on its roof once "taught" that the driver's seat does not drive); another seat of a kind whose
             * driver's seat is known is not the driver's: out at once, and that side counts a failure. */
            uint32_t vt = MEM32(object_ptr(vehicle));
            int myseat = (int16_t)MEM16(mine + 0x1FC), drv = -1, k;
            static uint32_t seat_veh = NONE_IDX;
            static DWORD seat_t;
            for (k = 0; k < s_vseat_n; k++) if (s_vseat[k].tag == vt && s_vseat[k].role == 1) { drv = s_vseat[k].seat; break; }
            if (seat_veh != vehicle) { seat_veh = vehicle; seat_t = now; }
            if (myseat >= 0 && drv < 0 && tv_thr > 1000 && dist3d(vp, tv_p0) > 3.0f && vehicle_others(vehicle, mine_idx) == 0) {
                vseat_set(vt, myseat, 1); s_mem_dirty = 1;
                bot_log("[BOT] memory: seat %d of %08X drives\n", myseat, vt);
            } else if (myseat >= 0 && drv >= 0 && myseat != drv && now - seat_t > 300 && now >= s_exit_until + 1500) {
                VSide *own = vside_get(vt, 0, 1);
                int sd = s_drive_side;
                if (own && sd >= 0 && sd < 4) { own->ok[sd] = 0; if (own->fail[sd] < 60000) own->fail[sd] += 3; }
                s_mem_dirty = 1;
                s_exit_until = now + 900; s_drive_throttle = 0; s_drive_t = now; s_drive_tries = 0; s_drive_keep = 1;
                bot_log("[BOT] driving: seat %d of %08X is not the driver's (seat %d is): out, another side next\n", myseat, vt, drv);
            }
        }
        if (s_drive_throttle > 0.4f && now - tv_prev < 300) tv_thr += now - tv_prev;
        tv_prev = now;
        if (tv_thr > 1000 && dist3d(vp, tv_p0) > 5.0f && !drove_has(MEM32(object_ptr(vehicle)))) {
            drove_add(MEM32(object_ptr(vehicle))); s_mem_dirty = 1;
            bot_log("[BOT] memory: vehicle kind %08X drives (not a turret)\n", MEM32(object_ptr(vehicle)));
        }
        if (tv_thr > 3000 && dist3d(vp, tv_p0) < 0.3f && s_turret_tag_n < 16 && !drove_has(MEM32(object_ptr(vehicle)))) {
            /* not moving under throttle: either a fixed turret or a seat that is not the driver's (a Scorpion's
             * side seats, got in from the right). Out and another side next time; a turret after 3 sides. */
            uint32_t vt = MEM32(object_ptr(vehicle));
            VSide *nd = vside_get(vt, 3, 1), *own = vside_get(vt, 0, 1);
            int k, nfail = 0, sd = s_drive_side;
            if (nd && sd >= 0 && sd < 4 && nd->fail[sd] < 60000) nd->fail[sd]++;
            if (own && sd >= 0 && sd < 4) { own->ok[sd] = 0; if (own->fail[sd] < 60000) own->fail[sd] += 3; }
            if (nd) for (k = 0; k < 4; k++) if (nd->fail[k]) nfail++;
            s_mem_dirty = 1;
            if (nfail >= 3 || sd < 0) {
                s_turret_tag[s_turret_tag_n++] = vt;
                mem_spot(SPOT_TURRET, vp);
                bot_log("[BOT] turret: vehicle kind %08X does not drive from %d sides: a turret (remembered at %.1f %.1f %.1f)\n",
                        vt, nfail, vp.x, vp.y, vp.z);
            } else {
                bot_log("[BOT] driving: vehicle %08X does not move from the seat on the %s (not the driver's): out, another side next\n",
                        vt, s_side_names[sd]);
                s_exit_until = now + 900; s_drive_throttle = 0; s_drive_t = now; s_drive_tries = 0; s_drive_keep = 1;
            }
            tv_thr = 0;
        }
        { static uint32_t in_v = NONE_IDX; static DWORD in_t;       /* just got in: the climb in is not "stuck" */
          if (s_solo && (in_v != vehicle || now - in_t > 3000)) { s_drive_stuck_t = now + 2000; s_drive_stuck_pos = v3_at(object_ptr(vehicle) + 0x64); s_vstuck_n = 0; }
          in_v = vehicle; in_t = now; }
{ const char *tn = tag_name(MEM32(object_ptr(vehicle))); s_st_riding = now; s_ng_tank = !tn ? 0 : strstr(tn, "scorpion") ? 1 : strstr(tn, "wraith") ? 2 : 0; }
        if (s_mode == BOT_LEAD) {
            /* lead: on to the goal; with a target, the facing code turns to it: close in from afar, back off when
             * close, stand and shoot in between */
            float gd = cap_have ? dist2d(vp, cap_g) : 0;
            s_drive_throttle = 0;
            if (target && nogun_alone && MEM32(target->obj + 0x14) == NONE_IDX && target->d < 45.0f) {
                /* no gun and nobody on one: the vehicle is the weapon. The facing code turns to it; drive
                 * through (keep the throttle on when close: backing off would give it time to dodge) */
                yerr0 = fabsf(wrap(atan2f(target->at.y - vp.y, target->at.x - vp.x) - yaw));
                s_drive_throttle = yerr0 < 0.6f ? 1.0f : 0.45f;
                if (now - s_ram_log > 4000) { s_ram_log = now; bot_log("[BOT] driving: no gun in this seat: running the enemy over (%.1f away)\n", target->d); }
            } else if (target && nogun_alone) {
                s_drive_throttle = cap_have && !cap_hold ? 0.6f : 0;   /* a vehicle target and no gun: drive on */
                if (cap_have) { want_yaw = atan2f(cap_g.y - vp.y, cap_g.x - vp.x); want_pitch = 0; facing_set = 1; }
            } else if (target && SET(S_SPEED) != 0 && cap_have && !cap_hold) {
                /* speedrun: an enemy on the way ahead is shot while driving at it; one off to the side or behind
                 * is left: face the goal and drive on */
                float gy = atan2f(cap_g.y - vp.y, cap_g.x - vp.x);
                float ty = atan2f(target->at.y - vp.y, target->at.x - vp.x);
                if (fabsf(wrap(ty - gy)) < 0.5f) s_drive_throttle = target->d < 6.0f ? 0.4f : 0.9f;
                else {
                    want_yaw = gy; want_pitch = 0; facing_set = 1;
                    yerr0 = fabsf(wrap(gy - yaw));
                    s_drive_throttle = yerr0 < 1.0f ? 1.0f : 0.4f;
                }
            } else if (s_fly_on && flyer && !(s_fly_on == 3 && target && MEM32(target->obj + 0x14) != NONE_IDX && target->d < 45.0f)) {      /* the campaign's flight: on to the goal, whoever shoots */
                float g3 = dist3d(vp, cap_g);
                steer_only = 1; facing_set = 1;
                if (s_fly_on == 2) { s_drive_throttle = 0; want_yaw = yaw; want_pitch = 0; }
                else if (s_fly_on == 3) {      /* holding: hover about there, looking out */
                    s_drive_stuck_t = now; s_drive_stuck_pos = vp; s_drive_throttle = 0;
                    want_yaw = wrap((now % 24000) / 24000.0f * 6.2832f); want_pitch = 0;
                    if (g3 > 4.0f) { want_yaw = atan2f(cap_g.y - vp.y, cap_g.x - vp.x); want_pitch = fly_pitch(vp, cap_g, 0); s_drive_throttle = fabsf(wrap(want_yaw - yaw)) < 0.6f ? 0.5f : 0.1f; }
                }
                else {
                    int last = dist3d(cap_g, s_fly_end) < 0.5f;
                    
                    want_yaw = atan2f(cap_g.y - vp.y, cap_g.x - vp.x); want_pitch = fly_pitch(vp, cap_g, 0);
                    yerr0 = fabsf(wrap(want_yaw - yaw));
                    s_drive_throttle = yerr0 > 1.0f ? 0.15f : yerr0 > 0.4f ? 0.5f : 1.0f;
                    if (last && g3 < 14.0f) s_drive_throttle *= 0.6f;
                    if (!last && yerr0 < 0.12f && g3 > 35.0f) s_boost_t = now + 150;
                    if (now - s_dive_fire < 200) { s_boost_t = 0; s_drive_throttle = yerr0 > 0.5f ? 0.2f : 1.0f; if (yerr0 < 0.07f && fabsf(want_pitch - pitch) < 0.07f && g3 < 50.0f) s_dive_trig = now; }
                    else if (fly_journey() && s_fly_mode && s_fly_pos < s_fly_n && yerr0 < 0.3f && dist3d(vp, s_fly_pt[s_fly_pos]) > 16.0f) s_boost_t = now + 150;      /* slow and straight is shot down */
                    if (fly_stay()) {      /* everything falls here, a Banshee not flown floats up: nose down against it, never off the throttle */
                        float d2 = dist2d(vp, cap_g), dz = cap_g.z - vp.z - 5.0f;
                        want_pitch = atan2f(dz, d2 > 5.0f ? d2 : 5.0f);
                        if (want_pitch < -1.1f) want_pitch = -1.1f;
                        if (want_pitch > 0.7f) want_pitch = 0.7f;
                        s_drive_throttle = yerr0 > 1.2f ? 0.4f : 1.0f;
                        if (yerr0 < 0.35f && g3 > 9.0f) s_boost_t = now + 150;      /* the other Banshees are not worth it: boost for the marker */
                    }
                }
                static DWORD low_t;      /* over the landing, low: out, wherever on it that is */
                if (s_fly_mode || ng_near(vp, 0.8f, 4.2f) < 0 || fabsf(vp.x - s_fly_end.x) > 18.0f || fabsf(vp.x - s_flights[s_fly_k].end.x) > 11.3f || fabsf(vp.y - s_flights[s_fly_k].end.y) > 7.5f || vp.z < s_flights[s_fly_k].foot.z - 0.8f || vp.z > s_flights[s_fly_k].foot.z + 3.8f) low_t = now;
                else { s_drive_throttle = 0; if (now - low_t > 150 && now > s_exit_until + 1500) { s_exit_until = now + 900; bot_log("[BOT] flight: down at %.1f %.1f %.1f, getting out\n", vp.x, vp.y, vp.z); } }
                if (now - fly_said > 3000) {
                    fly_said = now;
                    bot_log("[BOT] flight: point %d of %d, %.0f away, %.1f up, throttle %.1f, at %.1f %.1f %.1f, shields %.2f body %.2f\n", s_fly_pos + 1, s_fly_n, g3, cap_g.z - vp.z, s_drive_throttle, vp.x, vp.y, vp.z, s_my_sh, s_my_body);
                }
            } else if (strstr(s_mem_map, "08b_") && (s_ride_veh = vehicle, yard_siege(vp, MEMF(mine + 0xF0), target != NULL, now))) {
                /* the Wraith's shells go where it looks, and it steers by looking: so stand still to shoot, and drive in straight lines */
                V3 vf = v3_at(object_ptr(vehicle) + 0x70); float dh = dist2d(vp, s_yard_go), to = atan2f(s_yard_go.y - vp.y, s_yard_go.x - vp.x), away = wrap(to + 3.1416f);
                int back = s_yard == 2 || fabsf(wrap(to - atan2f(vf.y, vf.x))) > 1.4f;
                s_ride_wp = s_yard_go;
                if (dh > 4.5f && back) {
                    if (!target || fabsf(wrap(atan2f(target->at.y - vp.y, target->at.x - vp.x) - away)) > 0.75f) { want_yaw = away; want_pitch = 0; facing_set = 1; steer_only = 1; }
                    s_drive_throttle = -1.0f;
                } else if (dh > 4.5f) { want_yaw = to; want_pitch = 0; facing_set = 1; steer_only = 1; s_drive_throttle = dh < 9.0f ? 0.5f : 1.0f; }
                else { s_drive_throttle = 0; if (!target) { want_yaw = s_yard_look; want_pitch = 0; facing_set = 1; steer_only = 1; } }
            } else if ((s_ride_veh = vehicle, yard_siege(vp, MEMF(mine + 0xF0), target != NULL, now))) {
                /* Uprising's last yard: from the bend at its entrance the Ghost's guns reach all of it. Shoot, back round the
                 * corner when hurt, again, and on when nobody shows any more (2026-12-27: 40 runs through the crowd, none got past the ramp) */
                V3 dg = s_yard_go, dw;
                V3 vf = v3_at(object_ptr(vehicle) + 0x70);
                float dh = dist2d(vp, s_yard_go), ny = atan2f(vf.y, vf.x);
                int onw = dh > 1.0f && ng_drive(vp, s_yard_go, now, &dw);
                if (onw) dg = dw;
                s_ride_wp = dg;
                if (s_yard == 2 || (dh > 1.5f && dh < 9.0f && fabsf(wrap(atan2f(dg.y - vp.y, dg.x - vp.x) - ny)) > 1.7f)) {      /* backwards along the way, the nose (and the guns) on them */
                    float away = atan2f(vp.y - dg.y, vp.x - dg.x);
                    if (dh < 2.0f) away = s_yard_at == 2 ? -1.75f : s_yard_at ? -1.4f : 2.95f;
                    if (!target || fabsf(wrap(atan2f(target->at.y - vp.y, target->at.x - vp.x) - away)) > 0.7f) { want_yaw = away; want_pitch = 0; facing_set = 1; steer_only = 1; }
                    s_drive_throttle = dh > 1.5f ? -1.0f : 0.0f;
                } else if (dh > 2.0f) {
                    want_yaw = atan2f(dg.y - vp.y, dg.x - vp.x); want_pitch = 0; facing_set = 1; if (!target || dh > 5.0f) steer_only = 1;
                    s_drive_throttle = 0.7f;
                } else {
                    float ahead = (vp.x - s_yard_go.x) * cosf(ny) + (vp.y - s_yard_go.y) * sinf(ny);      /* rocks round its spot, never off it */
                    s_drive_throttle = !target ? 0.0f : ahead > 0.6f ? -0.6f : ahead < -0.6f ? 0.6f : (now / 700) & 1 ? 0.5f : -0.5f;
                    if (!target) { want_yaw = s_yard_look; want_pitch = 0; facing_set = 1; }
                }
                yerr0 = 0; s_drive_stuck_t = now; s_drive_stuck_pos = vp;
            } else if (s_solo && target && !flyer && (!s_ng_tank || (s_push_t && s_ng_tank == 2) || flood_drive() || (s_ng_tank == 1 && now - s_tank_go < 500)) && cap_have && !cap_hold && ng_on() &&
                       (s_push_t || now - s_tank_go < 500 || flood_drive() || drive_on() || s_lesson_n >= 2 || (s_through_t && now - s_through_t < 20000) || kind_near(en, n_en, EK_GUNNER, 30.0f) || MEMF(mine + 0xF0) < 0.35f || (MEMF(object_ptr(vehicle) + 0xEC) > 0 && MEMF(object_ptr(vehicle) + 0xEC) < 0.5f))) {
                /* the campaign: a place that beat it, a gun turret near by or hurt: not a duel in the open, past them and on
                 * (Outskirts' last stretch: stole a Ghost, sat trading shots with a Shadow's gun, 100 short of the end) */
                V3 dg = cap_g, dw;
                static DWORD said;
                s_through_t = now;
                if (ng_drive(vp, cap_g, now, &dw)) dg = dw;
                s_ride_wp = dg;
                want_yaw = atan2f(dg.y - vp.y, dg.x - vp.x); want_pitch = 0; facing_set = 1; steer_only = 1;
                yerr0 = fabsf(wrap(want_yaw - yaw));
                s_drive_throttle = yerr0 < 0.6f ? 1.0f : 0.4f;
                if (yerr0 < 0.3f && (gd > 10.0f || now - s_run_ride_t < 500)) s_boost_t = now + 150;
                if (now - said > 6000) { said = now; bot_log("[BOT] driving: past them, no duel here (%d deaths, %.0f to go)\n", s_lesson_n, gd); }
            } else if (target && DMK) {
                /* deathmatch with a gun: never a sitting target. Far: close in; near: back off; between: rock forward
                 * and back (1.5 s each way) while the facing code keeps the guns on it. A Banshee makes passes:
                 * on at it until 12, then back out to 25. */
                static int pass_out;
                if (flyer) {
                    if (target->d < 12.0f) pass_out = 1; else if (target->d > 25.0f) pass_out = 0;
                    s_drive_throttle = pass_out ? -0.6f : 0.8f;
                } else if (target->d > 30.0f) s_drive_throttle = 0.7f;
                else if (target->d < (s_ng_tank ? 14.0f : 8.0f)) s_drive_throttle = -0.6f;
                else s_drive_throttle = (now / 1500) & 1 ? 0.6f : -0.5f;
            } else if (target) {
                if (target->d > 25.0f) s_drive_throttle = 0.5f;
                else if (target->d < 10.0f) s_drive_throttle = -0.5f;
                if (s_solo && s_ng_tank == 1 && s_drive_throttle > 0 && ng_on()) {      /* not over an edge toward a far one (Delta Halo's court: on its roof) */
                    float k;
                    for (k = 2.0f; k < 5.1f; k += 1.0f) if (ng_near(v3(vp.x + cosf(yaw) * k, vp.y + sinf(yaw) * k, vp.z - 0.6f), 1.0f, 1.3f) < 0) { s_drive_throttle = k < 3.5f ? -0.4f : 0.0f; break; }
                }
            } else if (cap_have && flyer) {
                /* flying: look at the next point (a little above it) and go; slow when close or turning hard */
                float g3 = dist3d(vp, cap_g);
                want_yaw = atan2f(cap_g.y - vp.y, cap_g.x - vp.x); want_pitch = fly_pitch(vp, cap_g, 1.0f); facing_set = 1;
                yerr0 = fabsf(wrap(want_yaw - yaw));
                if (g3 > (s_solo && s_push_t ? 0.5f : 2.5f) && !cap_hold) s_drive_throttle = yerr0 > 1.2f ? 0.2f : yerr0 > 0.5f || g3 < 8.0f ? 0.6f : 1.0f;
                if (now - fly_said > 5000) {
                    fly_said = now;
                    bot_log("[BOT] flying: to %.1f %.1f %.1f (%.1f away, %.1f up), pitch %.2f, throttle %.1f, at %.1f %.1f %.1f\n",
                            cap_g.x, cap_g.y, cap_g.z, g3, cap_g.z - vp.z, want_pitch, s_drive_throttle, vp.x, vp.y, vp.z);
                }
            } else if (cap_have) {
                V3 dg = cap_g, dw;
                int onway = s_solo && ng_on() && ng_drive(vp, cap_g, now, &dw);
                s_ride_wp = onway ? dw : cap_g;
                if (onway) dg = dw;      /* alone in the campaign: along the floor map, not straight at the goal */
                want_yaw = atan2f(dg.y - vp.y, dg.x - vp.x); want_pitch = 0; facing_set = 1;
                yerr0 = fabsf(wrap(want_yaw - yaw));
                if (gd > (s_solo && s_push_t ? 0.5f : 3.0f) && !cap_hold) s_drive_throttle = yerr0 < (onway ? 0.6f : 1.0f) ? 1.0f : 0.4f;
                if (onway && yerr0 < 0.12f && gd > 40.0f) s_boost_t = now + 150;
            }
        } else {
        if (leader && !target) {
            want_yaw = atan2f(lead.y - vp.y, lead.x - vp.x); want_pitch = flyer ? fly_pitch(vp, lead, 1.5f) : 0; facing_set = 1;
        }
        if (flyer && leader && now - fly_said > 5000) {
            fly_said = now;
            bot_log("[BOT] flying: following, %.1f away (%.1f up), pitch %.2f, at %.1f %.1f %.1f\n",
                    dist3d(vp, lead), lead.z - vp.z, want_pitch, vp.x, vp.y, vp.z);
        }
        yerr0 = fabsf(wrap(atan2f(lead.y - vp.y, lead.x - vp.x) - yaw));
        s_drive_throttle = 0;
        if (leader && d > 7.0f) s_drive_throttle = target ? 0.5f : yerr0 < 1.0f ? 1.0f : 0.4f;
        if (target && nogun_alone && MEM32(target->obj + 0x14) == NONE_IDX && target->d < 25.0f && d < 40.0f) {
            float ye = fabsf(wrap(atan2f(target->at.y - vp.y, target->at.x - vp.x) - yaw));
            s_drive_throttle = ye < 0.6f ? 1.0f : 0.45f;
            if (now - s_ram_log > 4000) { s_ram_log = now; bot_log("[BOT] driving: no gun in this seat: running the enemy over (%.1f away)\n", target->d); }
        }
        }
        s_last_drive_veh = vehicle; s_last_drive_tag = MEM32(object_ptr(vehicle)); s_last_drive_t = now;
        if (!(s_solo && fly_stay()) && !(s_solo && s_ng_tank == 2 && strstr(s_mem_map, "08b_")) && !nogun_alone && !(s_boost_t && now - s_through_t < 1000) && !(cliffs_out() && s_push_t) && board_flee(vp, s_last_drive_tag, en, n_en, now)) {
            want_yaw = s_flee_yaw; want_pitch = 0; facing_set = 1; steer_only = 1; s_drive_throttle = 1.0f;
        }
        if (s_solo && !flyer && flood_drive() && vp.x > 427.0f && vp.x < 437.0f && fabsf(vp.y + 28.0f) < 6.0f && vp.z < -150.0f && now > s_exit_until + 3000) {      /* the way out at the end of the drive is a doorway for people (2026-12-29: sat in its Ghost before it and died, twice) */
            bot_log("[BOT] driving: the way out is too narrow for this: on foot from here\n"); s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; s_tunnel_t = now;
        }
        if (s_solo && !flyer && now - s_kit_t < 500 && dist2d(vp, s_kit_at) < 6.0f && now > s_exit_until + 3000) { bot_log("[BOT] driving: the weapon is %.1f away: getting out for it\n", dist2d(vp, s_kit_at)); s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; }
        if (s_solo && !flyer && !cliffs_out() && !flood_drive() && s_mode == BOT_LEAD && !target && n_en == 0 && s_ng_tank != 1) {      /* the way on is not for vehicles (the hospital's door: a minute in front of it in a Ghost) */
            static DWORD st_t, last; static V3 st;
            if (now - last > 1000 || dist2d(vp, st) > 1.2f) { st = vp; st_t = now; }
            last = now;
            if (now - st_t > 7000 && now > s_exit_until + 5000) { bot_log("[BOT] driving: 7 s on one spot with nobody about: on foot from here\n"); s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; s_tunnel_t = now; st_t = now; }
        }
        if (s_solo && !flyer && s_push_t && s_bunk_run && dist2d(vp, s_push_at) < 6.0f && fabsf(vp.z - s_push_at.z) < 2.5f && now > s_exit_until + 3000) { bot_log("[BOT] driving: at the bunker's door: out and in\n"); s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; }
        if (s_solo && !flyer && s_push_t && !cliffs_out() && dist3d(vp, s_push_at) < 7.0f) {      /* parked just short of the save place (Metropolis' park exit: 3 away for 95 s): the last steps on foot */
            static DWORD still_t; static V3 still;
            if (now - still_t > 60000 || dist2d(vp, still) > 0.8f) { still = vp; still_t = now; }
            if (now - still_t > 4000 && now > s_exit_until + 5000) { bot_log("[BOT] driving: standing %.1f short of the save place: on foot from here\n", dist3d(vp, s_push_at)); s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; still_t = now; }
        }
        static DWORD s_ram_t;
        if (cliffs_out() && !s_ng_tank && s_sv_hi >= 15 && s_yard == 0 && vp.x > 204.5f && vp.x < 210.5f && vp.y > 55.0f && vp.y < 60.5f && vp.z > 11.2f) {      /* wedged in the ramp between its rocks (19 times): the rest on foot */
            static DWORD still_t, last; static V3 still; static int tries;
            if (now - last > 12000) tries = 0;
            if (now - last > 1500 || dist2d(vp, still) > 1.2f) { still = vp; still_t = now; }
            last = now;
            if (now - still_t > 1200 && now - s_ram_t > 2500) {
                if (++tries > 4 && now > s_exit_until + 5000) { bot_log("[BOT] yard: wedged in the ramp at %.1f %.1f: out, on foot from here\n", vp.x, vp.y); s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; }
                else { s_ram_t = now; bot_log("[BOT] yard: wedged in the ramp at %.1f %.1f: back and at it again (%d)\n", vp.x, vp.y, tries); }
            }
        }
        s_tight_ride = cliffs_out() && !s_ng_tank;
        if (s_tight_ride && s_drive_throttle > 0) {      /* a Ghost goes where its nose points, not where he looks: full speed and boost only when both agree (Uprising 2026-12-27: slid into the rocks and on to its roof) */
            V3 vf = v3_at(object_ptr(vehicle) + 0x70);
            static DWORD slope_t; static float slope_yaw; float ne; V3 rail; float straight = 0;
            if (s_yard == 0 && s_ng_tank != 2 && yard_rail(vp, &rail, &straight)) { want_yaw = atan2f(rail.y - vp.y, rail.x - vp.x); want_pitch = 0; facing_set = 1; steer_only = 1; s_drive_throttle = (vp.x < 214.0f && vp.y > 36.0f && vp.y < 47.0f) || (vp.x > 213.0f && vp.y > 42.0f) ? 0.5f : 1.0f; s_ride_wp = rail; slope_t = 0; }      /* the corner before the bridge: over its edge at full speed, on its roof (2026-12-29) */

            if (s_ram_t && now - s_ram_t < 800) { s_drive_throttle = -1.0f; s_boost_t = 0; } else if (s_ram_t && now - s_ram_t < 2000) s_boost_t = now + 150;
            if (straight > 5.0f && !(vp.x < 214.0f && vp.y > 36.0f && vp.y < 54.0f && vp.z > 11.0f) && !(vp.x > 211.0f && vp.y > 42.0f) && fabsf(wrap(want_yaw - atan2f(vf.y, vf.x))) < 0.2f) { s_ride_wp = v3(vp.x + vf.x * 7.0f, vp.y + vf.y * 7.0f, vp.z); s_boost_t = now + 150; }
            if (straight == 0 && s_yard == 0 && vf.z < -0.2f) {      /* down a bank it rolls over when it turns: straight on to the foot of it (2 s at most) */
                if (!slope_t) { slope_t = now; slope_yaw = atan2f(vf.y, vf.x); }
                if (now - slope_t < 2000) { want_yaw = slope_yaw; want_pitch = 0; facing_set = 1; steer_only = 1; if (s_drive_throttle < 0.6f) s_drive_throttle = 0.6f; }
            } else if (vf.z > -0.1f) slope_t = 0;
            ne = fabsf(wrap(want_yaw - atan2f(vf.y, vf.x)));
            {   /* turning on the spot is not being stuck */
                static float n0; static DWORD last;
                float n1 = atan2f(vf.y, vf.x);
                if (now - last > 500 || fabsf(wrap(n1 - n0)) > 0.25f) { n0 = n1; s_drive_stuck_t = now; s_drive_stuck_pos = vp; }
                last = now;
            }
            if (s_drive_throttle < 0) ; else if (ne > 1.0f) s_drive_throttle = 0.2f; else if (ne > 0.5f && s_drive_throttle > 0.6f) s_drive_throttle = 0.6f;
            if ((ne > 0.3f || dist2d(vp, s_ride_wp) < 6.0f || fabsf(vf.z) > 0.22f) && !(s_ram_t && now - s_ram_t > 800 && now - s_ram_t < 2000 && ne < 0.4f)) s_boost_t = 0;
            if (fabsf(vf.z) > 0.3f && s_drive_throttle > 0.7f && vf.z < 0) s_drive_throttle = 0.7f;      /* downhill at full speed it rolls over */
        }
        {
            float hy = want_yaw;
            if (s_solo && s_ng_tank && target && s_mode == BOT_LEAD) { s_drive_stuck_t = now; s_drive_stuck_pos = vp; }     /* a tank rocking in a fight is not stuck */
            int u = drive_unstick(vp, yaw, &hy, &s_drive_throttle, now);
            if (s_fly_on && u && !s_fly_mode && fabsf(vp.x - s_flights[s_fly_k].end.x) < 15.0f && fabsf(vp.y - s_flights[s_fly_k].end.y) < 8.0f && vp.z > s_flights[s_fly_k].foot.z - 1.5f && vp.z < s_flights[s_fly_k].foot.z + 5.0f) { u = 0; s_drive_throttle = 1.0f; }      /* over the landing's lip: on, inward */
            if (s_fly_on && u && now >= s_fly_up && now >= s_exit_until) { s_fly_from = vp; if (gt_run(fly_open)) { s_fly_up = now + 3500; s_fly_up0 = s_fly_up; bot_log("[BOT] flight: caught at %.1f %.1f %.1f: off to %.1f\n", vp.x, vp.y, vp.z, s_fly_out); } s_fly_state = 0; u = 0; }      /* never out in the air: up and back, then a new way */
            if (s_fly_on && now < s_fly_up && fly_stay()) { if (s_fly_up - now > 1500) s_fly_up = now + 1500; want_yaw = s_fly_out; want_pitch = -0.2f; s_drive_throttle = 1.0f; facing_set = 1; steer_only = 1; s_fly_state = 0; }
            else if (s_fly_on && now < s_fly_up) { want_yaw = s_fly_out; want_pitch = 0.6f; if (now >= s_fly_up - 300 && vp.z < s_flights[s_fly_k].end.z + 4.0f && s_fly_up - s_fly_up0 < 9000 && dist2d(vp, s_flights[s_fly_k].end) < 34.0f) s_fly_up += 500; s_drive_throttle = fabsf(wrap(want_yaw - yaw)) < 1.0f ? 1.0f : 0.1f; facing_set = 1; steer_only = 1; s_fly_state = 0; }
            else if (u == 1) { want_yaw = hy; want_pitch = flyer ? 0.5f : 0; facing_set = 1; steer_only = 1; }   /* a Banshee climbs out */
            else if (u == 3) { s_exit_until = now + 900; s_drive_throttle = 0; s_turret_left = vehicle; s_tunnel_t = now; }
            else if (u == 2) {
                s_exit_until = now + 900; s_drive_throttle = 0;
                if (!s_solo && tv_last == vehicle && dist3d(vp, tv_p0) < 0.5f && s_drive_side >= 0 && s_drive_side < 4) {
                    /* never moved since getting in: not the driver's seat (a Scorpion's tread seats, 2026-12-05 auto71):
                     * out, and another side next time instead of giving the vehicle up */
                    uint32_t vt = MEM32(object_ptr(vehicle));
                    VSide *own = vside_get(vt, 0, 1);
                    if (own) { own->ok[s_drive_side] = 0; if (own->fail[s_drive_side] < 60000) own->fail[s_drive_side] += 3; }
                    s_mem_dirty = 1; s_drive_t = now; s_drive_tries = 0; s_drive_keep = 1;
                    bot_log("[BOT] driving: vehicle %08X never moved from the seat on the %s: not the driver's, another side next\n",
                            vt, s_side_names[s_drive_side]);
                } else s_turret_left = vehicle;
                s_wedge_at = vp; s_wedge_t = now;
            }
        }
        if (upside_exit(object_ptr(vehicle), now, &s_exit_until)) { s_drive_throttle = 0; if (now < s_exit_until && !cliffs_out()) s_turret_left = vehicle; }
        if (leader && MEM32(leader + 0x14) == NONE_IDX && dl < 6.0f && !s_drive_keep) {
            if (!s_drive_exit_t) s_drive_exit_t = now;
            if (now - s_drive_exit_t > 2000 && now > s_exit_until + 3000) {
                s_exit_until = now + 900;
                bot_log("[BOT] driving: the other player is on foot and close: getting out\n");
            }
        } else s_drive_exit_t = 0;
        /* deathmatch: a vehicle about to blow up takes the driver with it: out while it still holds together. The guide:
         * "Shields are down and the vehicle is smoking: bail out"; "rockets aimed at you and no cover: a moving player is
         * harder to lock than a vehicle" (a tank keeps going) */
        if (s_mp && (target || n_en > 0) && now > s_exit_until + 3000) {
            float vh = MEMF(object_ptr(vehicle) + 0xEC), sh = MEMF(mine + 0xF0);
            const char *vn = tag_name(MEM32(object_ptr(vehicle)));
            int tank = vn && (strstr(vn, "scorpion") || strstr(vn, "wraith"));
            const char *hv = target && target->d < 35.0f ? guide_heavy(target->obj) : NULL;
            const char *why = NULL;
            if (vh > 0.0f && vh < 0.2f) why = "the vehicle is nearly wrecked";
            else if (vh > 0.0f && vh < 0.35f && sh < 0.3f) why = "my shields are down and the vehicle is smoking";
            else if (!tank && hv && !strcmp(hv, "rockets") && vh > 0.0f && vh < 0.6f) why = "rockets on me and the vehicle is hurt";
            if (why) {
                s_exit_until = now + 900; s_turret_left = vehicle;
                bot_log("[BOT] deathmatch: %s (vehicle %.2f, shields %.2f): bailing out\n", why, vh, sh);
            }
        }
        /* slayer: a bot circled Ascension in a Banshee for 96% of a match, 0 kills and 0 deaths, and its team lost 3 against 4 (2026-12-29).
         * 40 s in the air without a kill: down, as soon as there is floor close under it, and none again this match */
        if (s_mp && !s_ob_mode && flyer) {
            static DWORD air_in, air_seen;
            if (now - air_seen > 2000) air_in = now;
            air_seen = now;
            if (now - air_in > 40000 && now - s_last_kill_t > 40000 && now > s_exit_until + 3000 && ng_on() && ng_near(v3(vp.x, vp.y, vp.z - 1.5f), 0.7f, 1.8f) >= 0) {
                s_exit_until = now + 900; s_turret_left = vehicle; s_air_dud = 1;
                bot_log("[BOT] flying: 40 s without a kill: down at %.1f %.1f %.1f, on foot for the rest of this match\n", vp.x, vp.y, vp.z);
            }
        }
        /* slayer: the same at the wheel. District: 229 of 480 s driving, 34 times stuck a match for each bot, hardly a kill; on all maps 33 kills
         * against 88 deaths in vehicles (2026-12-30). 5 times stuck or 45 s without a kill from it: on foot for this match. Not with a human aboard */
        if (s_mp && !s_ob_mode && !flyer && !is_turret(object_ptr(vehicle))) {
            static DWORD seen; static int kills;
            if (now - seen < 500) s_drv_ms += now - seen;
            seen = now;
            if (s_veh_kills != kills) { kills = s_veh_kills; s_drv_ms = 0; s_drv_bad = 0; }
            if ((s_drv_ms > 45000 || s_drv_bad >= 5) && now > s_exit_until + 3000 && !human_aboard(vehicle)) {
                if (!s_drive_dud) bot_log("[BOT] driving: %lu s and %d times stuck without a kill: on foot for the rest of this match\n", (unsigned long)(s_drv_ms / 1000), s_drv_bad);
                s_drive_dud = 1; s_exit_until = now + 900; s_turret_left = vehicle;
            }
        }
        if (s_solo && fly_stay()) s_exit_until = 0;
        if (now < s_exit_until) { hold_x = 1; s_drive_throttle = 0; }
    } else if (in_vehicle) {
        /* a passenger or gunner: no walking; get out when the leader is out of vehicles and away */
        if (leader && lead_vehicle == NONE_IDX && dl > 4.0f && now > s_exit_until + 3000) {
            s_exit_until = now + 900;
            bot_log("[BOT] leader left the vehicle: getting out\n");
        }
        /* deathmatch, no team mate: a vehicle of its own it ended up in (a turret, an empty vehicle got into on the way)
         * becomes the one it drives; any other seat (a Warthog gun, a passenger seat, beside an enemy) goes nowhere:
         * out after 3 s */
        /* the campaign alone too: a save loaded while it sat in a Ghost left it sitting there (2026-12-25, Outskirts) */
        if (DMK && !leader && now > s_exit_until + 3000 && MEM32(object_ptr(vehicle) + 0x14) == NONE_IDX &&
            (vehicle_others(vehicle, mine_idx) == 0 || (s_solo && (int16_t)MEM16(mine + 0x1FC) == 0)) && vehicle != s_turret_left) {
            s_drive_idx = vehicle; s_drive_t = now; s_drive_tries = 0; s_drive_keep = 1;
            bot_log("[BOT] in an empty %s: it is mine\n", is_turret(object_ptr(vehicle)) ? "turret" : "vehicle");
        } else if (DMK && !leader) {
            static DWORD idle_t; static uint32_t idle_v = NONE_IDX;
            if (idle_v != vehicle) { idle_v = vehicle; idle_t = now; }
            if (now - idle_t > 3000 && now > s_exit_until + 3000) {
                s_exit_until = now + 900; idle_v = NONE_IDX;
                bot_log("[BOT] in a seat that goes nowhere (nobody driving): getting out\n");
            }
        }
        if (s_solo && fly_stay()) s_exit_until = 0;
        if (now < s_exit_until) hold_x = 1;
    } else if (s_drive_idx != NONE_IDX && object_ptr(s_drive_idx)) {
        /* walking to its own vehicle: hold X beside it. Each try from another side (left = the driver's door,
         * right, front, back; 1.7 from its middle): a big vehicle's (a tank's) seats are only near one side */
        uint32_t dvo = object_ptr(s_drive_idx);
        V3 vp = v3_at(dvo + 0x64), dest;
        static const int dflt[4] = { 0, 1, 2, 3 }, dflt_turret[4] = { 3, 0, 1, 2 };   /* a turret: the seat is behind the gun */
        int k = vside_pick(MEM32(dvo), 0, s_drive_tries, s_mp && is_turret(dvo) ? dflt_turret : dflt);
        /* alone in the campaign, a tank or a Warthog: in from its sides only, and round the hull to get there. 2026-12-25
         * Metropolis: "left" was pressed standing in front of the Scorpion, its hull in the way, and all four tries failed */
        const char *dvn = s_newv ? tag_name(MEM32(dvo)) : NULL;
        int big = dvn && (strstr(dvn, "scorpion") || (s_solo && strstr(dvn, "wraith"))) ? 2 : dvn && strstr(dvn, "warthog") && (s_solo || !is_turret(dvo)) ? 1 : 0;
        /* the vehicle's own boarding points (its seat's entry marker, read from the map, 2026-12-25): within 1.75 (a tank)
         * or 1.25 (a Warthog) of it, on its side, facing it. The Scorpion's are 0.18 either side of its middle, the
         * Warthog's driver has one, 0.26 to the left */
        const char *dvk = tag_name(MEM32(dvo)); dvk = dvk && strrchr(dvk, '\\') ? strrchr(dvk, '\\') + 1 : "vehicle";
        if (big == 2 && k > 1) k = 0;
        if (big == 2 && (s_drive_tries & 2)) k ^= 1;
        if (big == 1) k = 0;
        dest = vside_point(dvo, k);
        int round_it = 0, at_door = 0;
        if (big) {
            V3 vf = v3_at(dvo + 0x70), wp;
            float fl = sqrtf(vf.x * vf.x + vf.y * vf.y);
            if (fl > 0.3f) {
                float sd = k == 0 ? 1.0f : -1.0f, len = big == 2 ? 3.4f : 2.7f, wid = big == 2 ? 2.3f : 1.9f, dx = me.x - vp.x, dy = me.y - vp.y, mf, ml, wf, wl;
                vf.x /= fl; vf.y /= fl;
                mf = dx * vf.x + dy * vf.y; ml = (-dx * vf.y + dy * vf.x) * sd;       /* ahead of its middle, out to the side wanted */
                if (ml < 1.2f && dist2d(me, dest) > 0.9f) {      /* not on that side yet: round the nearer end */
                    float es = mf >= 0 ? 1.0f : -1.0f;
                    wf = es * len; wl = fabsf(mf) < len - 0.6f && ml < 0 ? (ml < -wid + 0.4f ? ml : -wid) : wid;
                    if (fabsf(mf) < len - 0.6f && ml >= 0) wl = wid;
                    wp.x = vp.x + vf.x * wf - vf.y * wl * sd; wp.y = vp.y + vf.y * wf + vf.x * wl * sd; wp.z = me.z;
                    dest = wp; round_it = 1;
                } else if (fabsf(mf) > (big == 2 ? 0.9f : 0.8f) && ml < wid + 0.6f) {     /* on that side, but beside an end: along the hull to its middle, not across the corner */
                    wl = ml < wid - 0.3f ? wid + 0.3f : wid; wf = ml < wid - 0.3f ? mf : 0.0f;
                    wp.x = vp.x + vf.x * wf - vf.y * wl * sd; wp.y = vp.y + vf.y * wf + vf.x * wl * sd; wp.z = me.z;
                    dest = wp; round_it = 1;
                } else {
                    float el = (big == 2 ? 0.18f : 0.26f) * sd;
                    V3 door;
                    door.x = vp.x + vf.x * 0.08f - vf.y * el; door.y = vp.y + vf.y * 0.08f + vf.x * el; door.z = vp.z;
                    dest = door;
                    at_door = dist2d(me, door) < (big == 2 ? 1.6f : 1.15f);
                }
            }
        }
        int wr = (big == 2 || s_mp) && strstr(tag_name(MEM32(dvo)), "wraith") != NULL, wr_in = 0;
        if (wr) {      /* a Wraith: in from behind, on either side of its tail (its seat's entry markers in the map: 0.14 ahead, 0.23 up, looking
                        * back, out and up; within 2.0 and 50 degrees of that line, and looking at it) */
            V3 vf = v3_at(dvo + 0x70), m;
            float vl = sqrtf(vf.x * vf.x + vf.y * vf.y), dx = me.x - vp.x, dy = me.y - vp.y, mf, ml, sd, tf = -1.35f + 0.25f * (s_drive_tries % 3), tl = 0.95f - 0.10f * (s_drive_tries % 3), ex, ey, ez, el;      /* a little closer in and farther up with each try */
            at_door = 0;
            if (vl > 0.3f) {
                vf.x /= vl; vf.y /= vl;
                mf = dx * vf.x + dy * vf.y; ml = -dx * vf.y + dy * vf.x; sd = ml < 0 ? -1.0f : 1.0f; ml *= sd; k = sd > 0 ? 0 : 1;
                if (mf > 1.6f && ml < 2.0f) { tf = mf; tl = 2.4f; }      /* round its nose, along its side, in at the tail */
                else if (mf > -0.9f) { tf = -1.5f; tl = 2.3f; }
                dest = v3(vp.x + vf.x * tf - vf.y * tl * sd, vp.y + vf.y * tf + vf.x * tl * sd, me.z);
                m = v3(vp.x + vf.x * 0.14f - vf.y * 0.07f * sd, vp.y + vf.y * 0.14f + vf.x * 0.07f * sd, vp.z + 0.23f);
                ex = me.x - m.x; ey = me.y - m.y; ez = me.z + 0.35f - m.z; el = sqrtf(ex * ex + ey * ey + ez * ez);
                if (el > 0.1f && el < 2.0f) wr_in = ((ex * vf.x + ey * vf.y) * -0.58f + (-ex * vf.y + ey * vf.x) * sd * 0.41f + ez * 0.71f) / el > 0.66f;
            }
        }
        int fl = s_newv && is_flyer(dvo);
        if (fl) {      /* a Banshee has one way in: from behind, its entry marker is 0.32 back and looks backward */
            V3 vf = v3_at(dvo + 0x70);
            float vl = sqrtf(vf.x * vf.x + vf.y * vf.y), dx = me.x - vp.x, dy = me.y - vp.y, mf, ml, tf = MEMF(dvo + 0x78) < -0.35f ? -0.95f - 0.25f * (s_drive_tries % 3) : -1.15f, tl = 0;
            k = 3;
            if (vl > 0.3f) {
                vf.x /= vl; vf.y /= vl;
                mf = dx * vf.x + dy * vf.y; ml = -dx * vf.y + dy * vf.x;
                if (mf > -0.85f && !(mf < -0.5f && fabsf(ml) < 0.4f)) {        /* beside or before it: round its wing first */
                    tl = ml < 0 ? -1.9f : 1.9f;
                    if (fabsf(ml) > 1.4f) tf = -1.5f; else tf = mf;
                }
                dest = v3(vp.x + vf.x * tf - vf.y * tl, vp.y + vf.y * tf + vf.x * tl, me.z);
            }
        }
        int gh = s_newv && !big && !fl && !is_turret(dvo) && dvn && strstr(dvn, "ghost"), g_ok = 0, g_rnd = 0;
        V3 g_seat = vp;
        if (gh) {
            /* the game's own test for a Ghost's seat (entry marker 0.18 ahead of its middle, looking back; from the map and the
             * retail check, 2026-12-28): from the EYES within 1.25 of it, the view within 60 degrees of it, up and down too, and not
             * coming from the front (within 110 degrees of behind). Round its nose first, then right up to the seat */
            V3 vf = v3_at(dvo + 0x70), up = v3_at(dvo + 0x7C);
            float dx, dy, dz, l, mf, ml, h = sqrtf(vf.x * vf.x + vf.y * vf.y), sd;
            g_seat = v3(vp.x + vf.x * 0.18f + up.x * 0.16f, vp.y + vf.y * 0.18f + up.y * 0.16f, vp.z + vf.z * 0.18f + up.z * 0.16f);
            dx = g_seat.x - eye.x; dy = g_seat.y - eye.y; dz = g_seat.z - eye.z; l = sqrtf(dx * dx + dy * dy + dz * dz);
            if (l > 0.05f && h > 0.3f) {
                float away = (dx * vf.x + dy * vf.y + dz * vf.z) / l, look = (cosf(pitch) * (cosf(yaw) * dx + sinf(yaw) * dy) + sinf(pitch) * dz) / l;
                g_ok = l < 1.22f && look > 0.56f && away > -0.30f;
                mf = ((me.x - vp.x) * vf.x + (me.y - vp.y) * vf.y) / h; ml = ((me.y - vp.y) * vf.x - (me.x - vp.x) * vf.y) / h; sd = ml < 0 ? -1.0f : 1.0f;
                static uint32_t rnd_idx = NONE_IDX;      /* on its way round the nose: until it is well past the edge of the allowed side, or it goes back and forth at the edge */
                if (away < -0.22f) rnd_idx = s_drive_idx; else if (away > 0.05f || rnd_idx != s_drive_idx) rnd_idx = NONE_IDX;
                g_rnd = rnd_idx != NONE_IDX;
                if (g_rnd) dest = mf > 0.2f && fabsf(ml) < 1.2f ? v3(vp.x + (vf.x * mf - vf.y * 1.7f * sd) / h, vp.y + (vf.y * mf + vf.x * 1.7f * sd) / h, me.z) : v3(vp.x + (vf.x * -0.9f - vf.y * 1.5f * sd) / h, vp.y + (vf.y * -0.9f + vf.x * 1.5f * sd) / h, me.z);
                else dest = v3(g_seat.x, g_seat.y, me.z);
            }
        }
        int gt = 0;
        V3 g_back;
        float g_way, g_look;
        if (s_newv && gun_seat(dvo, &g_seat, &g_back, &g_way, &g_look)) {      /* a fixed gun: right up behind its barrel, round it first when in front */
            float dx = g_seat.x - eye.x, dy = g_seat.y - eye.y, dz = g_seat.z - eye.z, l = sqrtf(dx * dx + dy * dy + dz * dz), h = sqrtf(g_back.x * g_back.x + g_back.y * g_back.y);
            static uint32_t rnd = NONE_IDX;
            gt = gh = 1;
            if (l > 0.05f && h > 0.2f) {
                float bx = g_back.x / h, by = g_back.y / h, way = -(dx * g_back.x + dy * g_back.y + dz * g_back.z) / l;
                float look = (cosf(pitch) * (cosf(yaw) * dx + sinf(yaw) * dy) + sinf(pitch) * dz) / l;
                float mb = (me.x - g_seat.x) * bx + (me.y - g_seat.y) * by, ml = (me.y - g_seat.y) * bx - (me.x - g_seat.x) * by, sd = ml < 0 ? -1.0f : 1.0f;      /* behind the seat, off to its side */
                g_ok = l < 0.97f && look > g_look + 0.06f && way > g_way + 0.06f;
                if (mb < 0.05f) rnd = s_drive_idx; else if (mb > 0.35f || rnd != s_drive_idx) rnd = NONE_IDX;
                g_rnd = rnd != NONE_IDX && !g_ok;
                if (s_drive_tries >= 2) sd = -sd * (fabsf(ml) < 0.8f ? 1.0f : -1.0f);      /* the other way round it */
                if (g_rnd && fabsf(ml) < 0.8f) dest = v3(g_seat.x + bx * (mb - 0.1f) - by * 1.2f * sd, g_seat.y + by * (mb - 0.1f) + bx * 1.2f * sd, me.z);
                else if (g_rnd) dest = v3(g_seat.x + bx * 0.7f - by * 0.9f * sd, g_seat.y + by * 0.7f + bx * 0.9f * sd, me.z);
                else dest = v3(g_seat.x + bx * 0.45f, g_seat.y + by * 0.45f, me.z);
            }
            k = 3;
        }
        int press = gh ? dist2d(me, g_seat) < (gt ? 1.2f : 1.6f) && !g_rnd : fl ? dist2d(me, dest) < 0.35f && dist2d(me, vp) < 1.7f : wr ? (s_mp && now < s_board_until) || wr_in || (dist2d(me, dest) < 0.4f && dist2d(me, vp) < 2.2f) : big ? at_door || ((s_drive_try_t ? now - s_drive_try_t : now - s_drive_t) > 9000 && dist2d(me, vp) < 2.6f)
                        : dist2d(me, dest) < (s_mp || fl ? 0.5f : 0.9f) || (dist2d(me, vp) < (s_mp || fl ? 1.3f : 1.8f) && now > s_drive_try_t + 3000);
        (void)round_it;
        int off_level = s_newv && s_mp && fabsf(vp.z - me.z) > 1.4f && (gt || !is_turret(dvo));      /* on the roof above it (Coagulation's base: 36 tries at a Banshee 2.4 to 4.5 below) */
        if (off_level) press = 0;
        if (s_newv && (s_mp || gh) && !off_level && (gt || !is_turret(dvo)) && dist2d(me, vp) < 4.0f) s_brd_t = now;
        if (s_solo && wr && dist2d(me, vp) < 6.0f && now - s_drive_t < 14000) { s_wr_to = dest; s_wr_t = now; }
        static uint32_t over_idx = NONE_IDX; static DWORD over_t;
        if (((s_newf && s_solo) || s_mp) && !wr && (!fl || (s_mp && MEMF(dvo + 0x84) < 0.0f)) && !is_turret(dvo) && vehicle_overturned(dvo) && (over_idx != s_drive_idx || now - over_t < 9000)) {
            /* it lies on its roof: hold X close to its middle until it is upright, the tries at its seat count from then on */
            float d2 = dist2d(me, vp);
            if (over_idx != s_drive_idx) { over_idx = s_drive_idx; over_t = now; bot_log("[BOT] own vehicle: on its roof: turning it over first\n"); }
            if (d2 > 0.55f) { move.x = vp.x - me.x; move.y = vp.y - me.y; moving = 1; }
            if (d2 < 1.6f) { want_yaw = atan2f(vp.y - me.y, vp.x - me.x); want_pitch = atan2f(vp.z - me.z - 0.6f, d2 > 0.4f ? d2 : 0.4f); facing_set = 1; steer_only = 1; if (now % 1700 < 1500) hold_x = 1; }
            s_drive_tries = 0; s_drive_try_t = now - 2700; s_drive_t = now;
        } else if (press) {
            if (over_idx == s_drive_idx && !vehicle_overturned(dvo)) over_idx = NONE_IDX;
            if (now > s_drive_try_t + (wr && !s_mp ? 2000 : 3000)) {
                if (s_drive_tries > 0) vside_note(MEM32(dvo), 0, s_drive_side, 0);   /* the last try did not get it in */
                s_drive_try_t = now; s_board_until = now + (s_newv && (s_mp || gh) ? 2300 : 1500); s_drive_tries++; s_drive_side = k;
                if (s_mp && big && !at_door) { s_nodoor_idx = s_drive_idx; s_nodoor_t = now; }
                if (big) { V3 q = v3_at(dvo + 0x70); float ax = me.x - vp.x, ay = me.y - vp.y; bot_log("[BOT] own vehicle: %.1f ahead, %.1f left of its middle%s\n", ax * q.x + ay * q.y, ay * q.x - ax * q.y, at_door ? "" : " (no way to its door in 9 s)"); }
                bot_log("[BOT] own vehicle: %s, %s rules: getting in (try %d, %s side; %.1f from its middle, %.1f from the seat point, height %+.1f)\n", dvk, s_newv ? "new" : "old", s_drive_tries, s_side_names[k], dist2d(me, vp), dist2d(me, dest), vp.z - me.z);
            }
            if (gh && now < s_board_until) {
                steer_only = 1; facing_set = 1;
                want_yaw = atan2f(g_seat.y - me.y, g_seat.x - me.x);
                want_pitch = atan2f(g_seat.z - eye.z, dist2d(me, g_seat) > 0.3f ? dist2d(me, g_seat) : 0.3f);
                if (gt ? !g_ok && dist2d(me, dest) > 0.08f : dist2d(me, g_seat) > 0.6f) { move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1; }
            } else if (s_solo && !big && !fl && !is_turret(dvo) && now < s_board_until) {
                /* a Ghost lets one in within 1.25 of its seat and looking at it (its seat's entry radius and facing cone, read from
                 * the map 2026-12-27; pressed from 1.7 to 2.8 away and looking elsewhere: 8 tries, 1 in) */
                V3 vf = v3_at(dvo + 0x70), sp = v3(vp.x + vf.x * 0.18f, vp.y + vf.y * 0.18f, vp.z);
                steer_only = 1; facing_set = 1;
                want_yaw = atan2f(sp.y - me.y, sp.x - me.x);
                want_pitch = atan2f(sp.z + 0.1f - me.z - 0.6f, dist2d(me, sp) > 0.4f ? dist2d(me, sp) : 0.4f);
                if (dist2d(me, sp) > 0.8f) { move.x = sp.x - me.x; move.y = sp.y - me.y; moving = 1; }
            } else if ((s_mp || big || fl) && now < s_board_until) {
                /* multiplayer: holding X, keep closing on the seat and look at the vehicle (as a player does) */
                if (dist2d(me, dest) > (wr ? 0.08f : 0.3f)) { move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1; }      /* a Wraith: right up against it (0.3 short of it was out of reach) */
                /* a turret: look at the gun itself even with an enemy about (it is only taken during a fight) */
                if (!target || big || is_turret(dvo) || wr || (s_newv && s_mp)) {
                    if (big || (s_newv && s_mp)) steer_only = 1;
                    if (fl) want_pitch = atan2f(vp.z + 0.2f - me.z - 0.6f, dist2d(me, vp) > 0.4f ? dist2d(me, vp) : 0.4f);
                    want_yaw = atan2f(vp.y - me.y, vp.x - me.x); facing_set = 1;
                    if (is_turret(dvo) || (wr && s_mp)) { want_pitch = atan2f(vp.z - me.z - 0.6f, dist2d(me, vp) > 0.3f ? dist2d(me, vp) : 0.3f); steer_only = 1; }
                }
            }
        } else if (now >= s_board_until || gh) {
            V3 via;
            if (s_newv && ng_on() && (dist2d(me, vp) > 5.0f || off_level) && nav_next(me, s_mp ? v3(dest.x, dest.y, vp.z) : dest, now, &via)) dest = via;      /* not straight into a wall */
            move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1;
            if (!target) { want_yaw = atan2f(vp.y - me.y, vp.x - me.x); facing_set = 1; }
        }
        if (fl && now < s_board_until && MEMF(dvo + 0x78) < -0.35f) {      /* dropped on its nose: its way in points up and back, a jump behind it reaches that */
            static float top; static DWORD tt;
            if (tt != s_drive_try_t) { tt = s_drive_try_t; top = me.z; }
            if (me.z > top) top = me.z;
            if (now - s_drive_try_t < 180) s_jump_until = now + 60;
            else if (now + 80 > s_board_until && top > -900) { bot_log("[BOT] own vehicle: on its nose: jumped %.2f above its middle at most, %.1f from it\n", top - vp.z, dist2d(me, vp)); top = -999; }
            want_pitch = atan2f(vp.z + 0.1f - me.z - 0.6f, dist2d(me, vp) > 0.4f ? dist2d(me, vp) : 0.4f);
        }
        if (now < s_board_until && s_newv && (s_mp || gh) && (gt || !is_turret(dvo))) {
            /* the game looks once, when X has been down a quarter second: not facing the seat then, that press is lost however
             * long it is held (2026-12-28: every entry came 0.25 s after the press, 2 of 3 tries were lost turning) */
            static DWORD ok_t;
            if (gh ? !g_ok : fabsf(wrap(atan2f(vp.y - me.y, vp.x - me.x) - yaw)) > 0.6f) ok_t = 0;
            else { if (!ok_t || now - ok_t > 5000) ok_t = now; if ((now - ok_t) % 700 < 500) hold_x = 1; }
        } else if (now < s_board_until) hold_x = 1;
    } else if (leader && lead_vehicle != NONE_IDX && SET(S_VEH) != 0 && mode != BOT_HOLD && mode != BOT_OFF) {
        /* the leader is in a vehicle: the seat that goes with theirs. They drive (or ride in front): the gun at the
         * back. They are on the gun: the driver's door (front left). The third try is the front right seat.
         * A marine already in that seat: holding X there still tries to take it. */
        uint32_t vo = object_ptr(lead_vehicle);
        V3 vp = v3_at(vo + 0x64), vf = v3_at(vo + 0x70), dest;
        float lf, ll;
        int lrole = seat_role(leader, vo, &lf, &ll), job = lrole == 2 ? 2 : 1, side;
        static const int dflt_gun[4] = { 3, 0, 1, 2 }, dflt_drv[4] = { 0, 1, 2, 3 };
        (void)vf;
        side = vside_pick(MEM32(vo), job, s_board_tries, job == 1 ? dflt_gun : dflt_drv);
        dest = vside_point(vo, side);
        if (dist2d(me, dest) < 0.9f || (dist2d(me, vp) < 1.8f && now > s_board_t + 3000)) {
            if (now > s_board_t + 3000) {
                if (s_board_tries > 0 && s_board_veh == lead_vehicle) vside_note(s_board_tag, s_board_job, s_board_side, 0);
                s_board_t = now; s_board_until = now + 1500;
                s_board_side = side; s_board_job = job; s_board_tag = MEM32(vo); s_board_veh = lead_vehicle;
                if (++s_board_tries >= 3) bot_log("[BOT] no seat for me in that vehicle (3 tries): leaving it\n");
                else bot_log("[BOT] boarding the vehicle for the %s from the %s (try %d; the other player sits %s, %.1f ahead %.1f left)\n",
                             job == 1 ? "gun" : "driver's seat", s_side_names[side], s_board_tries,
                             lrole == 2 ? "on the gun" : lrole == 1 ? "driving" : "in front right", lf, ll);
                s_board_now = 0;
            }
        } else if (now >= s_board_until) {
            move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1;
            if (!target) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
        }
        if (now < s_board_until) hold_x = 1;
    } else if (s_mode == BOT_LEAD && mode == BOT_LEAD && !in_vehicle) {
        /* a lift: the way goes on straight down (or up) from here and a switch is on the wall nearby: walk to it,
         * face it, hold X, then back onto the lift and wait for the ride (the user, 2026-12-06 on The Arbiter: "press
         * the button (use X) for the elevator to go down ... there is a switch on the wall where they are") */
        static DWORD ctl_pressed_t, ctl_said;
        static int ctl_presses;
        V3 cat, gat = me;
        uint32_t gu = NONE_IDX;
        uint32_t ctl = NONE_IDX;
        /* the next point well below (or above) and not far across: a fight does not cancel it (auto115 walked
         * away from the switch when the elevator's guards showed up) */
        int lift = cap_have && fabsf(cap_g.z - me.z) > 3.0f && dist2d(me, cap_g) < 30.0f;
        V3 lp = me;
        uint32_t plat = NONE_IDX;
        if (s_solo && (strstr(s_mem_map, "04b_floodlab") || strstr(s_mem_map, "05a_deltaapproach"))) lift = 0;      /* its lifts are in the story's own steps */
        if (lift) { ctl = control_near(me, 9.0f, 2.5f, &cat); plat = lift_platform(me, 15.0f, &lp); }
        if (lift && s_solo && g_h2_ng_bsp == 3 && plat != NONE_IDX && lp.z < -5.5f && lp.y < -40.0f && strstr(s_mem_map, "01b_spacestation")) lift = 0;      /* Cairo's big lift is down: its slope is walked, and over it (s_ng_cross) */
        if (lift && ctl != NONE_IDX) {
            /* auto120 on The Arbiter: the platform (hanger_lift) starts at the bottom; the switch calls it up, then
             * the player steps on and presses again to ride down. Its place is the object's +0x30 (it moved from
             * z 42.5 to 64.3 after a press; +0x64 stays where it was built). */
            static float last_lz = -1e9f;
            static DWORD lz_moved_t, ride_said;
            float cd = dist2d(me, cat);
            int here = 0, on = 0, lift_moving = 0, want_press = 0;
            const char *what;
            { static DWORD dumped; if (now - dumped > 60000) { dumped = now; controls_dump(me, 20.0f); } }
            s_lift_t = now;
            if (plat != NONE_IDX) {
                if (fabsf(lp.z - last_lz) > 0.05f) { last_lz = lp.z; lz_moved_t = now; }
                lift_moving = now - lz_moved_t < 1500;
                here = fabsf(lp.z - me.z) < 1.5f;
                on = here && dist2d(me, lp) < 1.4f;   /* 1.8 counted 124.5 (behind the wall past the switch) as on it */
            }
            if (s_solo && !on && g_h2_ng_bsp == 3 && plat != NONE_IDX && me.z > 2.3f && me.y < -55.0f && lp.y < -50.0f && lp.z > -2.5f && strstr(s_mem_map, "01b_spacestation")) {
                /* Cairo's big lift: open to the landing only (y -60.5), along its sides there is a gap; it leaves by itself after 50 s,
                 * and nothing calls it back (2026-12-28: a minute at its side, then it went without him). Even just gone: down onto it */
                V3 to = lp;
                if (fabsf(me.x) > 2.2f) to = v3(me.y > -61.8f ? me.x : 0.0f, -62.5f, me.z);
                else { s_probe_off_until = now + 400; s_unstick_until = 0; s_cross_t = now; }
                what = "the platform is here: onto it from the front";
                move.x = to.x - me.x; move.y = to.y - me.y; moving = 1;
                if (!target) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
            } else if (plat == NONE_IDX) {
                want_press = now - ctl_pressed_t > 15000;
                what = "no platform seen: pressing the switch";
                if (!want_press && dist2d(me, cap_g) > 0.8f) { move.x = cap_g.x - me.x; move.y = cap_g.y - me.y; moving = 1; }
            } else if (!here) {
                /* the platform is at another level: call it, then wait at the edge (never walk into the shaft) */
                if (lift_moving) what = "the platform is on its way: waiting for it";
                else if (now - ctl_pressed_t > 8000) { want_press = 1; what = "the platform is at another level: calling it"; }
                else what = "called the platform: waiting for it";
            } else if (!on) {
                /* by the route map, not a straight line: from the far side (x 125-132) the straight line runs into the
                 * back of the switch's wall at x 124.5 (2026-12-07, auto125/126: the user saw him behind it) */
                V3 to = lp, wp;
                if (nav_next(me, lp, now, &wp)) { to = wp; what = "the platform is here: getting on (by the route map)"; }
                else what = "the platform is here: getting on";
                move.x = to.x - me.x; move.y = to.y - me.y; moving = 1;
                if (!target) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
            } else {
                /* on it: stay in the middle; press once it stands still (the switch rides along on it) */
                /* stay in the middle while it moves or just after a press; to press, walk right up to the switch
                 * (2026-12-07: pressing from 1.1-1.2 away did nothing; the user nudged him forward and it went) */
                if ((lift_moving || now - ctl_pressed_t <= 6000) && dist2d(me, lp) > 0.7f) { move.x = lp.x - me.x; move.y = lp.y - me.y; moving = 1; }
                if (lift_moving) what = "riding the platform";
                else if (now - ctl_pressed_t > 6000 && cd < 2.5f) {
                    V3 op = leader ? v3_at(leader + 0x30) : lp;
                    int other_on = !leader || (fabsf(op.z - lp.z) < 1.5f && dist2d(op, lp) < 2.2f);
                    want_press = 1;
                    what = other_on ? "on the platform: pressing the switch to go"
                                    : "on the platform: pressing the switch to go (the other player is not on it yet)";
                }
                else what = cd < 2.5f ? "on the platform: waiting for it to go" : "on the platform, the switch is off it: waiting";
            }
            if (want_press) {
                if (!target || cd < 1.8f) {
                    want_yaw = atan2f(cat.y - me.y, cat.x - me.x);
                    want_pitch = atan2f(cat.z - (me.z + 0.6f), cd > 0.3f ? cd : 0.3f);
                    facing_set = 1;
                }
                /* where to press from: on the platform, a spot 0.55 in from the switch toward the platform's middle
                 * (2026-12-07: from 1.1-1.2 away the press did nothing; walking straight at the switch took him round
                 * behind the wall, x 124.5-125.3, the user saw); calling from another level: walk up to 0.6 */
                int press_ok;
                if (on) {
                    float ux = lp.x - cat.x, uy = lp.y - cat.y, ul = sqrtf(ux * ux + uy * uy);
                    V3 st = cat;
                    if (ul > 0.1f) { st.x = cat.x + ux / ul * 0.55f; st.y = cat.y + uy / ul * 0.55f; }
                    if (dist2d(me, st) > 0.2f) { move.x = st.x - me.x; move.y = st.y - me.y; moving = 1; }
                    press_ok = dist2d(me, st) < 0.35f && ((me.x - cat.x) * ux + (me.y - cat.y) * uy) > 0.0f;
                } else {
                    if (cd > 0.6f) { move.x = cat.x - me.x; move.y = cat.y - me.y; moving = 1; }
                    press_ok = cd < 1.5f;
                }
                if (press_ok && fabsf(wrap(want_yaw - yaw)) < 0.35f) {
                    hold_x = 1;
                    if (!s_ctl_hold_t) s_ctl_hold_t = now;
                    if (now - s_ctl_hold_t > 700) {
                        ctl_pressed_t = now; s_ctl_hold_t = 0; ctl_presses++;
                        bot_log("[BOT] lift: pressed X at the switch %08X (%.1f %.1f %.1f), press %d; platform %s at z %.1f, me at %.1f\n",
                                ctl, cat.x, cat.y, cat.z, ctl_presses, plat != NONE_IDX ? "seen" : "not seen", lp.z, me.z);
                    }
                }
            } else s_ctl_hold_t = 0;
            if (now - ctl_said > 4000 || (lift_moving && now - ride_said > 2000)) {
                ctl_said = now; ride_said = now;
                bot_log("[BOT] lift: %s (way goes %s to %.1f; platform %08X at %.1f %.1f %.1f%s; switch %08X %.1f away; me %.1f %.1f %.1f)\n",
                        what, cap_g.z < me.z ? "down" : "up", cap_g.z, plat, lp.x, lp.y, lp.z, lift_moving ? ", moving" : "",
                        ctl, cd, me.x, me.y, me.z);
            }
        } else if (cap_have && !cap_hold && leader && s_trail_n > 1 && dl < 30.0f &&
                   dist2d(lead, cap_g) < dist2d(me, cap_g) - 3.0f &&
                   (s_stuck_tries >= 1 || now - s_cap_t > 8000 || now < s_their_path_until)) {
            /* the other player got farther along than me and I am stuck: go the way they went, along their trail
             * (2026-12-07 The Arbiter: Chief went up the side ramp over the ledge, Captain kept walking into the wall) */
            static DWORD said;
            int k, near_k = 0;
            float nd = 1e9f;
            V3 dest;
            for (k = 0; k < s_trail_n; k++) {
                float d = dist3d(me, s_trail[k]);
                if (d < nd) { nd = d; near_k = k; }
            }
            if (near_k + 1 < s_trail_n && nd < 1.2f) near_k++;   /* at that point already: the next one */
            dest = s_trail[near_k];
            if (now >= s_their_path_until) s_their_path_until = now + 12000;   /* keep at it 12 s, not frame by frame */
            s_guide_t = now;                                    /* not lost: the give-up clock waits */
            if (now - said > 5000) {
                said = now;
                bot_log("[BOT] lead: stuck, the other player is farther along (%.1f vs %.1f from point %d): taking their path, "
                        "trail point %d of %d at %.1f %.1f %.1f\n", dist2d(lead, cap_g), dist2d(me, cap_g), s_cap_i, near_k,
                        s_trail_n, dest.x, dest.y, dest.z);
            }
            move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1;
            if (!target) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
        } else if (cap_have && !cap_hold && !target && !(s_solo && ng_on() && !s_st_wait) && SET(S_GUIDE) != 0 &&
                   (gu = guide_find(me, my_team, mine, s_cap_i + 3 < s_prog_n ? prog_v(s_cap_i + 3) : cap_g, now, &gat)) != NONE_IDX) {
            /* a friendly AI walking our way: follow it, 2.5 behind */
            static DWORD said;
            V3 dest = gat, wp;
            s_guide_t = now;
            if (gu != s_guide || now - said > 5000) {
                bot_log("[BOT] guide: %s friendly %08X at %.1f %.1f %.1f (%.1f away; next way-forward point %d %.1f away)\n",
                        gu != s_guide ? "following a" : "still following the", gu, gat.x, gat.y, gat.z, dist3d(me, gat),
                        s_cap_i, dist3d(me, cap_g));
                s_guide = gu; said = now;
            }
            if (dist2d(me, gat) > 2.5f) {
                if (s_stuck_tries >= 2 || now < s_follow_route_until) { if (nav_next(me, dest, now, &wp)) { dest = wp; s_route_used = 1; } }
                move.x = dest.x - me.x; move.y = dest.y - me.y; moving = 1;
                want_yaw = atan2f(move.y, move.x); facing_set = 1;
            }
        } else if (cap_have && !cap_hold) {
            V3 dest = cap_g;
            /* stuck once going to this point: the route map the whole way to it, not just 10 s (auto117: it
             * walked straight back into the post at the walkway's end, 112.8 0.6, 60 times) */
            if (s_stuck_tries >= 2 && s_route_pt != s_cap_i) {
                s_route_pt = s_cap_i;
                bot_log("[BOT] lead: got stuck going to point %d: keeping to the route map until it is reached\n", s_cap_i);
            }
            if (s_cap_route || s_stuck_tries >= 2 || now < s_follow_route_until || s_route_pt == s_cap_i) {
                V3 wp;
                if (nav_next(me, dest, now, &wp)) { dest = wp; s_route_used = 1; }
            }
            move.x = dest.x - me.x; move.y = dest.y - me.y;
            /* there (an objective that says "stay here": a plant spot, a hill): standing still is not being stuck */
            moving = move.x * move.x + move.y * move.y > 0.0625f;
            if (s_solo && !moving && dist2d(me, cap_g) > 1.0f && move.x * move.x + move.y * move.y > 0.0009f) moving = 1;      /* only a point on the way, not the place itself */
            if (!target && moving) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
        }
    } else if (s_leading && (mode == BOT_FOLLOW || mode == BOT_DEFEND) && !in_vehicle) {
        V3 dest;
        if (lead_next(me, now - s_threat_seen_t < 5000, now, &dest)) {
            /* the straight line got it stuck: the route map's way to the same point */
            if (s_stuck_tries >= 2 || now < s_follow_route_until) {
                V3 wp;
                if (nav_next(me, dest, now, &wp)) { dest = wp; s_route_used = 1; }
            }
            move.x = dest.x - me.x; move.y = dest.y - me.y;
            moving = 1;
            if (!target) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
        }
    } else if ((mode == BOT_FOLLOW || mode == BOT_DEFEND || mode == BOT_REGROUP) && leader) {
        V3 dest;
        float stop = mode == BOT_DEFEND ? 1.2f : SET(S_FOLLOW) + (s_mode == BOT_AUTO ? 1.2f : 0.0f);
        if (leader_on_machine(lead, now)) stop = 0.9f;  /* a lift (or a door): get on it with them */
        while (s_trail_n && dist3d(me, s_trail[0]) < 0.7f) trail_pop();
        /* skip ahead: a later trail point close by means the bot can cut the corner */
        if (s_trail_n > 2) {
            for (i = s_trail_n - 1; i > 0; i--)
                if (dist3d(me, s_trail[i]) < 1.2f && fabsf(s_trail[i].z - me.z) < 0.5f) {
                    memmove(s_trail, s_trail + i, sizeof s_trail[0] * (s_trail_n - i)); s_trail_n -= i; break;
                }
        }
        /* the leader in plain view and the way there flat (every trail point within 0.3 of its height): the old
         * trail is not needed, go straight there. Stairs and ramps keep the trail: seen over a railing, the leader
         * is not reachable in a straight line. Stuck four times over: the trail leads somewhere it cannot follow;
         * drop it too. */
        float trail_dz = fabsf(lead.z - me.z);
        for (i = 0; i < s_trail_n; i++) if (fabsf(s_trail[i].z - me.z) > trail_dz) trail_dz = fabsf(s_trail[i].z - me.z);
        if (s_trail_n > 1 && dl < 15.0f && trail_dz < 0.3f && los_of(leader_idx, now) == 1) {
            s_trail_n = 0;
            trail_add(lead);
        } else if (s_stuck_tries >= 4 && s_trail_n > 1 && trail_dz >= 0.3f && s_skips_here < 2) {
            /* on stairs a straight line to the leader is worse: skip the trail point it cannot reach instead */
            bot_log("[BOT] trail point %.1f %.1f %.1f skipped after %d tries (not level with the leader)\n",
                    s_trail[0].x, s_trail[0].y, s_trail[0].z, s_stuck_tries);
            trail_pop(); if (s_trail_n > 1) trail_pop();
            if (dist2d(me, s_skip_pos) < 2.0f) s_skips_here++; else { s_skips_here = 1; s_skip_pos = me; }
            s_stuck_tries = 0;
        } else if (s_stuck_tries >= 4 && s_trail_n > 1 && s_skips_here >= 2) {
            /* skipping points got it nowhere (still in the same spot): the trail is no use from here */
            bot_log("[BOT] trail dropped: skipping points got me nowhere; heading for the leader\n");
            s_follow_route_until = now + 10000;
            s_trail_n = 0; s_stuck_tries = 0; s_skips_here = 0;
            trail_add(lead);
        } else if (s_stuck_tries >= 4 && s_trail_n > 1) {
            bot_log("[BOT] trail dropped after %d tries; heading for the leader\n", s_stuck_tries);
            s_follow_route_until = now + 10000;
            s_trail_n = 0; s_stuck_tries = 0;
            trail_add(lead);
        }
        if (dl > stop) {
            dest = s_trail_n ? s_trail[0] : lead;
            /* no trail to follow and the straight line got it stuck: the learned route to the leader */
            if (s_trail_n <= 1 && now < s_follow_route_until) {
                V3 wp;
                if (nav_next(me, lead, now, &wp)) { dest = wp; s_route_used = 1; }
            }
            move.x = dest.x - me.x; move.y = dest.y - me.y;
            moving = 1;
            if (dl > SET(S_FACE) || mode == BOT_REGROUP) { want_yaw = atan2f(move.y, move.x); facing_set = 1; }
        } else if (trail_dz < 0.3f) {                  /* close, same floor: the trail starts over from here */
            s_trail_n = 0;
            trail_add(lead);
        }
    } else if (mode == BOT_HOLD && s_hold_set) {
        if (dist2d(me, s_hold_pos) > SET(S_HOLDR)) { move.x = s_hold_pos.x - me.x; move.y = s_hold_pos.y - me.y; moving = 1; }
    } else if (mode == BOT_ATTACK) {
        Enemy *go = target ? target : hidden ? hidden : n_en ? &en[0] : NULL;
        if (go && go != target && go->unit == s_dm_ign) go = NULL;   /* deathmatch: given up on that hidden one */
        /* auto: only enemies near the other player are worth closing in on */
        if (go && s_mode == BOT_AUTO && leader && !s_leading && dist2d(go->at, lead) > s_tether_now) go = NULL;
        if (go && s_leading && go->d > s_tether_now) go = NULL;
        if (s_solo && go && enemy_kind(go->obj) == EK_DRONE && (go != target || go->d < 16.0f)) go = NULL;      /* fliers come to it: no running after them */
        if (go && s_mode == BOT_AUTO && s_flank && leader && go->unit == s_flank_unit) {
            /* a point flank_dist to the side of the enemy, square to the line from the leader to it */
            float dx = go->at.x - lead.x, dy = go->at.y - lead.y, n = sqrtf(dx * dx + dy * dy);
            if (n > 0.5f) {
                V3 fp;
                float fd = SET(S_FLANKD);
                fp.x = go->at.x - dy / n * fd * s_flank_sign;
                fp.y = go->at.y + dx / n * fd * s_flank_sign;
                fp.z = go->at.z;
                if (dist2d(me, fp) > 1.5f && go->d > 3.0f) { move.x = fp.x - me.x; move.y = fp.y - me.y; moving = 1; }
                else if (go->d > 2.5f) { move.x = go->at.x - me.x; move.y = go->at.y - me.y; moving = 1; }
            }
        } else if (go && (go->d > (s_solo && go->los == 1 ? solo_range(go->d, enemy_kind(go->obj)) : ATTACK_DIST) || (DMK && go != target))) {
            /* deathmatch: a hidden one, even a close one (behind a wall), is gone round to by the route map below */
            move.x = go->at.x - me.x; move.y = go->at.y - me.y; moving = 1;
        }
        else if (!go && leader && dl > SET(S_FOLLOW)) { move.x = lead.x - me.x; move.y = lead.y - me.y; moving = 1; }
        if (s_solo && s_dash && !s_push_hard && target && target->los == 1 && target->d < 7.0f && enemy_kind(target->obj) == EK_FLOOD && holds_deadly(target->obj)) {      /* not past one with a shotgun: shoot it first */
            static DWORD said;
            if (now - said > 3000) { said = now; bot_log("[BOT] running: a Flood with a gun that kills at once, %.1f away: shooting it first\n", target->d); }
        } else if (s_solo && s_dash && cap_have && !cap_hold && ng_on() && !(s_aboard_t && now - s_aboard_t < 1500 && now - s_deck_t > 1500)) {
            V3 wp;
            go = NULL; moving = 0;
            if (nav_next(me, cap_g, now, &wp)) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_route_used = 1; }
            if (moving) {      /* somebody in the way: round them, not against them (Delta Halo's stairs: 7 s against an elite) */
                static int side; static DWORD side_t, side_said;
                float l = sqrtf(move.x * move.x + move.y * move.y), ux, uy;
                int k, blk = -1;
                if (l > 0.01f) {
                    ux = move.x / l; uy = move.y / l;
                    for (k = 0; k < n_en; k++) {
                        float ex = en[k].at.x - me.x, ey = en[k].at.y - me.y, f = ex * ux + ey * uy, s = ey * ux - ex * uy;
                        if (en[k].d < 2.2f && f > 0.0f && fabsf(s) < 0.75f && fabsf(en[k].at.z - me.z) < 1.2f) { blk = k; if (now - side_t > 900) side = s > 0 ? -1 : 1; }
                    }
                    if (blk >= 0) {
                        int t2;
                        for (t2 = 0; t2 < 2; t2++) {
                            float a = side * (en[blk].d < 1.2f ? 1.45f : 0.9f), nx = ux * cosf(a) - uy * sinf(a), ny = ux * sinf(a) + uy * cosf(a);
                            if (ng_near(v3(me.x + nx * 0.9f, me.y + ny * 0.9f, me.z), 0.45f, 0.8f) >= 0 || t2) { move.x = nx * 3; move.y = ny * 3; break; }
                            side = -side;
                        }
                        side_t = now;
                        if (now - side_said > 3000) { side_said = now; bot_log("[BOT] running: round an enemy %.1f ahead\n", en[blk].d); }
                    }
                }
            }
        }
        /* a crowd it died to here: too near while they come on: back off, shooting */
        if (s_solo && s_stand > 0 && target && target->d < s_stand - 4.0f && target->d > 2.2f && ng_on()) {
            int c;
            for (c = s_crumb_n - 1; c >= 0; c--)
                if (dist2d(s_crumb[c], target->at) > target->d + 3.0f && dist3d(s_crumb[c], me) < 25.0f) {
                    V3 wp, to = s_crumb[c];
                    if (nav_next(me, to, now, &wp)) to = wp;
                    move.x = to.x - me.x; move.y = to.y - me.y; moving = 1; go = NULL;
                    break;
                }
        }
#define NEEDLES (s_solo && s_cur_wk >= 0 && !strcmp(s_wk[s_cur_wk].key, "needler"))      /* its burst takes his own shields too: from 1.0 at a Sentinel full to nothing in half a second (2026-12-28) */
        /* body against body the blow and the shots go past (melee under 0.6: 0 of 10 hit, 1.0 to 1.2: 6 of 10; Cairo 2026-12-28): a step back */
        if (s_solo && !s_dash && !s_push_t && target && target->los == 1 && dist2d(target->at, me) < (NEEDLES ? 2.2f : 0.8f) && fabsf(target->at.z - me.z) < 1.0f && enemy_kind(target->obj) != EK_HUNTER && ng_on()) {
            float ax = me.x - target->at.x, ay = me.y - target->at.y, al = sqrtf(ax * ax + ay * ay), aa; int t;
            aa = al > 0.05f ? atan2f(ay, ax) : wrap(yaw + 3.1416f);
            for (t = 0; t < 5; t++) {      /* straight back, or off to a side where there is floor */
                float b = aa + (t & 1 ? 0.6f : -0.6f) * ((t + 1) / 2);
                if (ng_near(v3(me.x + cosf(b) * 0.8f, me.y + sinf(b) * 0.8f, me.z), 0.45f, 0.6f) >= 0) { move.x = cosf(b); move.y = sinf(b); moving = 1; go = NULL; break; }
            }
        }
        /* the straight line ran it into a wall: the learned route to the same place instead */
        if (moving && go && (now < s_noapproach_until || (DMK && go != target) || (s_solo && ng_on()))) {
            V3 wp, goal = v3(me.x + move.x, me.y + move.y, go->at.z);
            if (nav_next(me, goal, now, &wp)) { move.x = wp.x - me.x; move.y = wp.y - me.y; s_route_used = 1; }
            else if (s_solo && ng_on() && go == target && go->los == 1 && go->d > 5.0f && !s_cross_0) { move.x = move.y = 0; moving = 0; }      /* in view with no way to it: shoot from here */
            else if (s_solo && ng_on() && go != target && go->los != 1 && !s_cross_0 && ng_near(me, 0.8f, 1.0f) >= 0) { s_noway_unit = go->unit; s_noway_t = now; }
        }
    }

    /* ---- ammo: low on rounds, walk over a weapon of the same kind (the game tops up the ammo); out of rounds in
     * every weapon it carries, go and hold X on any weapon with rounds (picks it up, or swaps the empty one for it).
     * Not while a target is in view unless it is dry; never farther than the tether from the other player. ---- */
    if (s_solo && s_push_end && now - s_empty_look > 500) { s_empty_look = now; s_all_empty = !in_vehicle && all_empty(mine); }
    if (!s_push_end) s_all_empty = 0;
    if (s_solo && !in_vehicle && !s_ob_carry) {
        static DWORD look; uint32_t gi;
        if (s_grab_t && s_pick_idx != NONE_IDX && now - s_pick_t < 7000) s_grab_t = now;
        else if (now - look > 250) {
            look = now;
            if ((gi = flood_grab(mine, me, en, n_en, now)) != NONE_IDX) {
                if (now - s_grab_t > 1000) bot_log("[BOT] weapons: a %s lies %.1f away, %d enemies about: taking it\n", strstr(tag_name(MEM32(object_ptr(gi))), "blade") ? "sword" : strstr(tag_name(MEM32(object_ptr(gi))), "flak") ? "fuel rod gun" : strstr(tag_name(MEM32(object_ptr(gi))), "needler") ? "needler" : "shotgun", dist2d(v3_at(object_ptr(gi) + 0x64), me), n_en);
                s_grab_t = now; s_pick_idx = gi; s_pick_t = now; s_pick_near = 0; s_pick_hold = 0; s_pick_same = 0; s_pick_ammo0 = 0; s_pick_want = 1;
            }
        }
    }
#define DRY_RUN (s_solo && s_push_t && s_push_hard && s_dry_run == s_push_t)
#define GRABBING (s_grab_t && now - s_grab_t < 500)
    if (DRY_RUN && s_pick_idx != NONE_IDX) {      /* that run: only a gun that lies ahead of him, and one is enough */
        uint32_t po = object_ptr(s_pick_idx); V3 pa = po ? v3_at(po + 0x64) : me;
        if (!po || dist3d(pa, me) > 5.0f || (now - s_dry_run > 6000 && dist3d(pa, me) > 1.8f) || dist2d(pa, s_push_at) > dist2d(me, s_push_at) + 0.5f || !all_empty(mine)) s_pick_idx = NONE_IDX;
    }
    if (s_solo && s_bunk_run && s_push_t) s_pick_idx = NONE_IDX;      /* the bunker's door first (a rifle 25 away turned him round half way, 2026-12-28) */
    if (s_ob_carry || (s_push_end && !s_all_empty && !GRABBING)) s_pick_idx = NONE_IDX;   /* carrying the flag, ball or bomb: X would drop it for a weapon */
    if (s_solo && !in_vehicle && s_push_end) {      /* on a run too: what is in its hands (2026-12-26: it pressed the switch every 1.2 s, back and forth) */
        uint32_t wi, w = current_weapon(mine, &wi); int k;
        if (w) {
            s_cur_wk = wkind(MEM32(w)); s_hr_now = s_cur_wk >= 0 ? hunter_rank(s_cur_wk) : 0; s_oth_wk = -1;
            for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4); if (o != NONE_IDX && o != wi && object_ptr(o)) { s_oth_wk = wkind(MEM32(object_ptr(o))); break; } }
        }
    }
    if (!in_vehicle && !s_ob_carry && (!s_push_end || s_all_empty || GRABBING)) {      /* a run with nothing left to shoot: a gun on the way first */
        uint32_t widx, w = current_weapon(mine, &widx), other = 0, other_idx = NONE_IDX;
        int k, cur_rounds, other_rounds = 0, energy, need = 0;
        if (w && s_weapon_type < 0) {
            s_weapon_type = object_type(widx);
            bot_log("[BOT] weapons are object type %d (machines taken as 7)\n", s_weapon_type);
        }
        for (k = 0; k < 4; k++) {
            uint32_t o = MEM32(mine + 0x218 + k * 4);
            if (o != NONE_IDX && o != widx && object_ptr(o)) { other = object_ptr(o); other_idx = o; break; }
        }
        (void)other_idx;
        cur_rounds = w ? weapon_rounds(w) : 0;
        energy = w && s_wpn_max == 0 && !mag_of(MEM32(w)) && !(energy_named(MEM32(w)) && cur_rounds <= 10);     /* no magazine ever seen in its kind: an energy weapon (one with an empty battery counts as empty) */
        if (other) other_rounds = weapon_rounds(other);
        int weak = 0;
        if (s_solo && w && !sword_in(w)) {      /* alone with a plasma pistol and next to nothing beside it: any better gun lying about */
            int cp = strstr(tag_name(MEM32(w)), "plasma_pistol") != NULL, op = other && strstr(tag_name(MEM32(other)), "plasma_pistol");
            weak = (cp || op) && !strstr(tag_name(MEM32(w)), "flak_cannon") && !strstr(tag_name(MEM32(w)), "rocket_launcher") && (cp || cur_rounds <= 12) && (!other || op || (!sword_in(other) && other_rounds + (int16_t)MEM16(other + 0x22C) <= 12));
        }
        if (cliffs_out() && w && !weak && strstr(tag_name(MEM32(w)), "shotgun") && (!other || (!sword_in(other) && other_rounds + (int16_t)MEM16(other + 0x22C) <= 40))) weak = 2;      /* open ground with next to nothing but a shotgun */
        if (w && !energy && cur_rounds == 0 && (!other || (other_rounds == 0 && MEM16(other + 0x22C) == 0))) need = 2;
        else if (w && !energy && cur_rounds <= (energy_named(MEM32(w)) ? 10 : s_wpn_max)) need = 1;
        if (s_solo && need == 1 && other && !sword_in(other) && !strstr(tag_name(MEM32(other)), "plasma_pistol") && other_rounds + (int16_t)MEM16(other + 0x22C) >= 40) need = 0;      /* the other gun is well filled: that one first (2026-12-28: left the fight every 90 s for a gun a floor up) */
        if (!w && s_solo) {     /* empty hands (the start of Cairo Station): any weapon lying about */
            if (s_weapon_type < 0) s_weapon_type = 2;
            need = 2;
        }
        if (weak && !need) need = 1;
        if (need == 2) { if (!s_dry_t) s_dry_t = now; } else s_dry_t = 0;
        if (DMK && w) {   /* deathmatch: the kinds it carries, and time with the one in its hands */
            static DWORD wt;
            static int pc = -1, po = -1;
            s_cur_wk = wkind(MEM32(w)); s_hr_now = s_cur_wk >= 0 ? hunter_rank(s_cur_wk) : 0;
            s_oth_wk = other ? wkind(MEM32(other)) : -1;
            if (s_cur_wk >= 0 && s_cur_wk != pc && s_cur_wk != po) wsp_taken(s_cur_wk, me, now);
            if (s_oth_wk >= 0 && s_oth_wk != pc && s_oth_wk != po) wsp_taken(s_oth_wk, me, now);
            if (s_solo && other && (s_cur_wk != pc || s_oth_wk != po)) bot_log("[BOT] weapons: carrying the %s (%d) and the %s (%d)\n", wk_name(s_cur_wk), cur_rounds, wk_name(s_oth_wk), other_rounds);
            pc = s_cur_wk; po = s_oth_wk;
            if (s_cur_wk >= 0) s_wk_ms[s_cur_wk] += wt && now - wt < 1000 ? (now - wt ? now - wt : 1) : 1;
            wt = now;
        }
        s_all_dry = need == 2 || (w && cur_rounds <= 3 && other && other_rounds <= 3 && !MEM16(w + 0x22C) && !MEM16(other + 0x22C) && !sword_in(w) && !sword_in(other));
        s_ckp_rounds = !w ? 0 : (sword_in(w) || (other && sword_in(other))) ? 99 : cur_rounds + (int16_t)MEM16(w + 0x22C) + other_rounds + (other ? (int16_t)MEM16(other + 0x22C) : 0);
        if (s_solo && now - s_gon_t < 500 && need < 2 && s_ckp_rounds <= 45 && (!target || target->d > 5.0f)) need = 2;      /* on the gondola with little left: the guns of the dead before the next ones board */
        if (s_pick_idx == NONE_IDX) s_pick_want = 0;
        if (s_pick_idx != NONE_IDX) {
            uint32_t po = object_ptr(s_pick_idx);
            int done = !po || MEM32(po + 0x14) != NONE_IDX;   /* gone, or someone holds it */
            if (done) {
                bot_log("[BOT] weapon pickup: %s\n", po && MEM32(po + 0x14) == mine_idx ? "picked it up" :
                        s_pick_same && cur_rounds > s_pick_ammo0 ? "took its ammo" : "it is gone");
                if (s_pick_want && po && MEM32(po + 0x14) == mine_idx)
                    bot_log("[BOT] weapons: now using the %s\n", wk_name(wkind(MEM32(po))));
                s_pick_idx = NONE_IDX;
            } else if (s_pick_same && cur_rounds > s_pick_ammo0) {
                bot_log("[BOT] weapon pickup: took its ammo (%d -> %d rounds)\n", s_pick_ammo0, cur_rounds);
                s_pick_idx = NONE_IDX;
            } else {
                /* 2026-12-07 auto153: six of the bots' chosen weapons were given up -- an enemy came in view 2 away from
                 * the weapon, or the straight walk stalled at a ledge. Getting there shouldn't decide it (the user:
                 * "pickups not a problem to deter them, it should be the use and decision"): time allowed grows with
                 * the distance, the walk takes the route map (below), a chosen weapon is dropped only for an enemy
                 * right on it while the weapon is still more than 3 away. */
                DWORD allow = 9000 + (DWORD)(s_pick_d0 * 800.0f);
                float wd = dist3d(v3_at(po + 0x64), me);
                const char *why = NULL;
                if (allow > 30000) allow = 30000;
                if (now - s_pick_t > allow) why = "took too long";
                else if (s_pick_near && now - s_pick_near > (s_newf && n_en && MEMF(mine + 0xF0) < 0.1f ? 1500u : s_solo ? 9000u : 4000u)) why = "at it 4 s and it didn't come up";
                else if (need == 0 && !s_pick_want) why = "ammo is fine now";
                else if (GRABBING) why = NULL;
                else if (LOOTING) why = NULL;
                else if (target && need < 2 && (s_pick_want ? target->d < (s_solo ? 3.5f : 6.0f) && wd > 3.0f : target->d < (s_solo ? 6.0f : 12.0f))) why = "an enemy is too close";
                else if (s_retreat && need < 2 && !(s_pick_want && wd < 3.0f)) why = "falling back";
                if (why) {
                    bot_log("[BOT] weapon pickup: given up (%s; %.1f away after %.1f s, set off %.1f away)\n", why, wd,
                            (now - s_pick_t) / 1000.0f, s_pick_d0);
                    if (s_solo) s_solo_took = 0;      /* the gun beside it is still worth a try */
                    if (now - s_pick_t > allow || s_pick_near) {
                        pick_ban(s_pick_idx, now);
                        if (s_solo) { s_pick_bad_at = v3_at(po + 0x64); s_pick_bad_t = now; }
                    }
                    s_pick_idx = NONE_IDX;
                }
            }
        }
        /* dry in every weapon: cover does nothing for it, the weapon comes first (2026-12-05: Chief's pickups were
         * dropped the moment it took cover, over and over) */
        if (s_pick_idx == NONE_IDX && need && !(s_solo && need < 2 && (s_push_end || (s_drive_idx != NONE_IDX && cliffs_out()))) && (!s_retreat || need == 2) && now - s_pick_scan > 700 &&
            (!target || need == 2 || target->d > (s_solo ? 6.0f : 12.0f))) {
            float d;
            uint32_t found;
            int auto_tether = s_mode == BOT_AUTO && leader;
            s_pick_scan = now;
            s_find_good = weak; s_find_level = s_solo && need == 1 && !weak;
            found = find_ground_weapon(me, need == 1 && w && !weak ? MEM32(w) : NONE_IDX, need == 2 ? DRY_RUN ? 5.0f : (now - s_dry_t > 8000 ? s_solo ? 50.0f : 30.0f : s_solo && foes_end() ? 35.0f : 14.0f) : weak ? (weak == 2 ? 30.0f : 14.0f) : 9.0f,
                                       auto_tether ? &lead : NULL, SET(S_TETHER), now, &d);
            s_find_good = 0; s_find_level = 0;
            if (found != NONE_IDX && s_solo && now - s_gon_t < 500 && !gon_has(v3_at(object_ptr(found) + 0x64))) { pick_ban(found, now); found = NONE_IDX; }      /* not in this car */
            if (found != NONE_IDX && s_solo && ng_on() && now - s_gon_t > 500 && s_st_reach && (d > 2.0f || fabsf(object_ptr(found) ? MEMF(object_ptr(found) + 0x6C) - me.z : 0) > 0.9f)) {      /* no way to it on foot: 16 s against a wall for each (Regret's third tower, 2026-12-29) */
                int na = ng_near(me, 1.2f, 1.2f), nb = ng_near(v3_at(object_ptr(found) + 0x64), 1.2f, 1.0f);
                if (na >= 0 && story_flood(na) > 150 && (nb < 0 || s_st_reach[nb] != 1)) { bot_log("[BOT] weapon pickup: no way to the one %.1f away: another\n", d); pick_ban(found, now); found = NONE_IDX; s_pick_scan = now - 500; }
            }
            if (found != NONE_IDX) {
                uint32_t fo = object_ptr(found);
                s_pick_idx = found; s_pick_t = now; s_pick_near = 0; s_pick_hold = 0;
                s_pick_same = !energy_named(MEM32(fo)) && ((w && MEM32(fo) == MEM32(w)) || (other && MEM32(fo) == MEM32(other)));       /* an energy weapon is swapped (hold X), not topped up */
                s_pick_ammo0 = cur_rounds;
                bot_log("[BOT] %s (%d rounds left): going for a %s weapon %.1f away (%d rounds in it)\n",
                        need == 2 ? "out of ammo" : "low on ammo", cur_rounds, s_pick_same ? "same kind of" : "new",
                        d, weapon_rounds(fo));
            }
        }
        /* deathmatch: another kind of weapon it can see (line of sight, within 15): tried or not by a roll against how
         * open it is (dm_openness, dm_weapon_goal); the roll stays the same for a minute, so it doesn't keep asking */
        if (DMK && w) {
            static DWORD scan_t, said_t;
            static uint32_t said_idx = NONE_IDX;
            if (DRY_RUN || s_pick_idx != NONE_IDX || need || s_retreat || s_ob_urgent || (target && target->d < (s_solo ? 5.0f : 18.0f))) s_wlook_idx = NONE_IDX;
            else if (s_wlook_idx != NONE_IDX) {
                uint32_t lo = object_ptr(s_wlook_idx);
                int seen = lo ? los_of(s_wlook_idx, now) : 0;
                if (!lo || MEM32(lo + 0x14) != NONE_IDX || now - scan_t > 3000) s_wlook_idx = NONE_IDX;
                else if (seen >= 0) {
                    uint32_t idx = s_wlook_idx;
                    int k = wkind(MEM32(lo)), j;
                    V3 at = v3_at(lo + 0x64);
                    s_wlook_idx = NONE_IDX;
                    if (seen == 1 && k >= 0) {
                        const char *why;
                        float open = dm_openness(now, &why), want, roll;
                        uint32_t h;
                        for (j = 0; j < s_wseen_n; j++) if (s_wseen[j].k == k && dist3d(s_wseen[j].at, at) < 4.0f) break;
                        if (j == s_wseen_n) {
                            if (s_wseen_n < 12) s_wseen_n++;
                            else { int o = 0; for (j = 1; j < 12; j++) if (s_wseen[j].t < s_wseen[o].t) o = j; j = o; }
                            s_wseen[j].k = k; s_wseen[j].went = 0; s_wseen[j].trip = 0;
                            bot_log("[BOT] weapons: saw a %s at %.1f %.1f %.1f\n", wk_name(k), at.x, at.y, at.z);
                        }
                        s_wseen[j].at = at; s_wseen[j].t = now;
                        wsp_seen(k, at, now);
                        want = wk_pull(k, 1) - wk_pull(s_cur_wk, 0) + open * 0.8f + (other ? 0.0f : s_solo ? 1.2f : 0.35f) - 0.45f;
                        if (s_mp) want = wk_pull(k, 1) - wk_pull(s_cur_wk, 0) + open * 0.6f + (other ? 0.0f : 0.3f) - 0.2f;
                        if (s_solo && other && s_cur_wk >= 0 && s_oth_wk >= 0) {
                            int gone = other_rounds == 0 && !sword_in(other);      /* the other one is empty */
                            int weak_oth = gone || s_wk[s_oth_wk].power < s_wk[s_cur_wk].power;
                            want = gone || s_wk[k].power > s_wk[weak_oth ? s_oth_wk : s_cur_wk].power + 0.04f ? 1.0f : -1.0f;
                            if (!gone && strstr(s_wk[k].key, "plasma_rifle") && !strcmp(s_wk[weak_oth ? s_oth_wk : s_cur_wk].key, "smg") && (strstr(s_mem_map, "06a_") || strstr(s_mem_map, "06b_") || strstr(s_mem_map, "04b_"))) want = -1.0f;      /* the Flood have no shields: rounds */
                            if (s_drones >= 3 && (!strcmp(s_wk[k].key, "smg") || strstr(s_wk[k].key, "plasma_rifle")) &&      /* a swarm of Drones: something that sprays */
                                strcmp(s_wk[s_cur_wk].key, "smg") && strcmp(s_wk[s_oth_wk].key, "smg") && !strstr(s_wk[s_cur_wk].key, "plasma_rifle") && !strstr(s_wk[s_oth_wk].key, "plasma_rifle")) want = 1.0f;
                            else if (s_drones && !gone && want > 0 && !(s_drones < 3 && s_wk[k].power >= 0.35f)) want = -1.0f;      /* and keeps it until they are gone */
                            if (s_drones >= 3 && want > 0) weak_oth = gone || s_wk[s_oth_wk].band != 2;      /* the rifle stays */
                            if (!strcmp(s_wk[k].key, "shotgun") && now - s_aboard_t < 1000 && s_wk[s_cur_wk].band && s_wk[s_oth_wk].band) {       /* the Scarab's inside is narrow */
                                want = 1.0f; weak_oth = gone || s_wk[s_oth_wk].band == 2;
                            }
                            if (!gone && !energy_named(MEM32(lo)) && weapon_rounds(lo) + (int16_t)MEM16(lo + 0x22C) <= (BLASTS(k) ? 1 : 10)) want = -1.0f;      /* next to nothing in it (a handful of rods or rockets is a full one) */
                            if (!strcmp(s_wk[k].key, "shotgun") && now - s_deck_t < 1500 && (BLASTS(s_cur_wk) || BLASTS(s_oth_wk)) && weapon_rounds(lo) + (int16_t)MEM16(lo + 0x22C) >= 5) {      /* over the Scarab: the rockets are no use on a grate nor inside, the shotgun is */
                                want = 1.0f; weak_oth = BLASTS(s_oth_wk) != 0;
                            }
                            if (want > 0 && !gone && now - s_solo_took < 20000 && s_solo_took > s_life_t) want = -1.0f; else if (want > 0 && !(weak_oth && now - s_switch_t <= 1500)) s_solo_took = now;      /* not back and forth */
                            if (gone && target && target->d < 14.0f && cur_rounds > 10) want = -1.0f;      /* not an empty gun in hand with one of them there (Gravemind: six seconds of it at 3 away) */
                            if (gone && s_boss_t && now - s_boss_t < 1000) want = -1.0f;      /* round Tartarus' platform there is no going for it */
                            if (want > 0 && weak_oth && now - s_switch_t > 1500) {      /* the weak one in hand first; the pickup on the next look */
                                s_switch_t = now; want = -1.0f; s_solo_swap = now + 6000;
                                s_pick_idx = idx; s_pick_t = now; s_pick_near = 0; s_pick_hold = 0; s_pick_same = 0;
                                s_pick_ammo0 = other_rounds; s_pick_want = 1; idx = said_idx; said_t = now;
                                bot_log("[BOT] weapons: the %s out, to change it for the %s\n", wk_name(s_oth_wk), wk_name(k));
                            } else if (want > 0 && weak_oth) want = -1.0f;
                        }
                        h = (idx * 2654435761u) ^ ((now / 60000u) * 40503u);
                        h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
                        roll = (float)(h & 0xFFFF) / 65536.0f;
                        if (roll < want && s_drive_idx != NONE_IDX && !in_vehicle && dist2d(me, at) > 4.0f) {
                            /* on its way to a vehicle or a turret: one goal at a time (2026-12-08 Foundation: a battle
                             * rifle 13 away pulled it off the turret it was walking to); the weapon stays remembered */
                        } else if (roll < want) {
                            s_pick_idx = idx; s_pick_t = now; s_pick_near = 0; s_pick_hold = 0; s_pick_same = 0;
                            s_pick_ammo0 = cur_rounds; s_pick_want = 1;
                            bot_log("[BOT] weapons: trying the %s %.1f away instead of the %s (%s, open %.2f, want %.2f, roll %.2f)\n",
                                    wk_name(k), dist2d(at, me), wk_name(s_cur_wk), why, open, want, roll);
                        } else if (idx != said_idx || now - said_t > 60000) {
                            said_idx = idx; said_t = now;
                            bot_log("[BOT] weapons: a %s %.1f away: sticking with the %s (%s, open %.2f, want %.2f, roll %.2f)\n",
                                    wk_name(k), dist2d(at, me), wk_name(s_cur_wk), why, open, want, roll);
                        }
                    }
                }
            } else if (now - scan_t > 1200) {
                uint32_t size, hw, data, i;
                float best = s_solo && target ? 8.0f : 15.0f;
                scan_t = now;
                if (s_weapon_type >= 0 && pool(0x4ECBD0, &size, &hw, &data))
                    for (i = 0; i < hw; i++) {
                        uint32_t e = data + i * size, obj, idx;
                        int k;
                        V3 at;
                        float d;
                        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(obj = MEM32(e + 8))) continue;
                        if (MEM32(obj + 0x14) != NONE_IDX) continue;
                        k = wkind(MEM32(obj));
                        if (k < 0 || k == s_cur_wk || k == s_oth_wk) continue;
                        if (weapon_rounds(obj) <= (energy_named(MEM32(obj)) ? 15 : 0)) continue;
                        idx = ((uint32_t)MEM16(e) << 16) | i;
                        if (pick_banned(idx, now)) continue;
                        at = v3_at(obj + 0x64);
                        if (fabsf(at.z - me.z) > 3.0f) continue;
                        d = dist3d(at, me);
                        if (d < best) { best = d; s_wlook_idx = idx; s_wlook_at = v3(at.x, at.y, at.z + 0.3f); }
                    }
            }
        }
        /* ammo spots (2026-12-06, the walkthrough's stashes: a dead Marine's rifles on the middle floor, the niche
         * past the Hunters): every 5 s, weapons with rounds lying within 20 are remembered (one spot per 3 units);
         * dry for 12 s with nothing in reach, it walks to the nearest remembered spot not tried in the last 2 min */
        {
            static DWORD note_t, tried_t[8];
            static V3 tried_at[8];
            static int ammo_goal = -1;
            int k;
            if (now - note_t > 5000 && s_weapon_type >= 0 && s_mem_map[0]) {
                uint32_t size, hw, data, j;
                note_t = now;
                if (pool(0x4ECBD0, &size, &hw, &data))
                    for (j = 0; j < hw; j++) {
                        uint32_t e = data + j * size, o;
                        V3 at;
                        int close_by = 0, n_ammo = 0;
                        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(o = MEM32(e + 8))) continue;
                        if (MEM32(o + 0x14) != NONE_IDX || weapon_rounds(o) <= 0) continue;
                        at = v3_at(o + 0x64);
                        if (dist2d(at, me) > 20.0f || fabsf(at.z - me.z) > 3.0f) continue;
                        for (k = 0; k < s_spot_n && !close_by; k++)
                            if (s_spots[k].kind == SPOT_AMMO) { n_ammo++; if (dist3d(v3(s_spots[k].x, s_spots[k].y, s_spots[k].z), at) < 3.0f) close_by = 1; }
                        if (!close_by && n_ammo < 60) mem_spot(SPOT_AMMO, at);   /* a cap: the memory is shared with falls and deaths */
                    }
            }
            if (need != 2 || s_pick_idx != NONE_IDX || DRY_RUN) ammo_goal = -1;
            else if (now - s_dry_t > 12000) {
                if (ammo_goal >= 0 && (ammo_goal >= s_spot_n || s_spots[ammo_goal].kind != SPOT_AMMO)) ammo_goal = -1;
                if (ammo_goal >= 0 && dist2d(v3(s_spots[ammo_goal].x, s_spots[ammo_goal].y, s_spots[ammo_goal].z), me) < 2.5f) {
                    int old = 0;
                    for (k = 1; k < 8; k++) if (tried_t[k] < tried_t[old]) old = k;
                    tried_at[old] = v3(s_spots[ammo_goal].x, s_spots[ammo_goal].y, s_spots[ammo_goal].z); tried_t[old] = now;
                    bot_log("[BOT] ammo spot reached: nothing left to take there\n");
                    ammo_goal = -1;
                }
                if (ammo_goal < 0) {
                    float best = 150.0f;
                    for (k = 0; k < s_spot_n; k++) {
                        V3 sp = v3(s_spots[k].x, s_spots[k].y, s_spots[k].z);
                        float d = dist2d(sp, me);
                        int j, skip = 0;
                        if (s_spots[k].kind != SPOT_AMMO || d < 2.5f || d >= best || spot_bogus(sp)) continue;
                        if (s_mode == BOT_AUTO && leader && dist2d(sp, lead) > 35.0f) continue;
                        for (j = 0; j < 8; j++) if (tried_t[j] && now - tried_t[j] < 120000 && dist3d(tried_at[j], sp) < 3.0f) skip = 1;
                        if (!skip) { best = d; ammo_goal = k; }
                    }
                    if (ammo_goal >= 0)
                        bot_log("[BOT] out of ammo, none in reach: going to the ammo spot at %.1f %.1f %.1f (%.0f away)\n",
                                s_spots[ammo_goal].x, s_spots[ammo_goal].y, s_spots[ammo_goal].z, best);
                }
                if (ammo_goal >= 0) {
                    V3 g = v3(s_spots[ammo_goal].x, s_spots[ammo_goal].y, s_spots[ammo_goal].z), wp;
                    if (!nav_next(me, g, now, &wp)) wp = g;
                    move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1;
                    if (!target) { want_yaw = atan2f(wp.y - me.y, wp.x - me.x); facing_set = 1; }
                }
            }
        }
        if (s_solo && s_pick_idx != NONE_IDX && now - s_press_t < 300 && dist3d(s_press_at, me) < 3.0f && !GRABBING) {      /* at a switch: no gun farther off now (2026-12-29: two minutes between the plug's switch and a gun) */
            static DWORD p0, p1;
            if (now - p1 > 3000) p0 = now;
            p1 = now;
            if (now - p0 < 20000 && object_ptr(s_pick_idx) && dist3d(v3_at(object_ptr(s_pick_idx) + 0x64), me) > 1.2f) s_pick_idx = NONE_IDX;
        }
        s_pick_on = 0;
        if (s_pick_idx != NONE_IDX && object_ptr(s_pick_idx)) {
            static DWORD d0_t;
            V3 at = v3_at(object_ptr(s_pick_idx) + 0x64), wp = at;
            float d = dist2d(at, me);
            if (d0_t != s_pick_t) { d0_t = s_pick_t; s_pick_d0 = dist3d(at, me); }
            s_pick_at = at; s_pick_on = 1;
            if (d < 1.0f && fabsf(at.z - me.z) < 1.2f) {
                if (!s_pick_near) s_pick_near = now;
                /* hold X; again if it didn't take (the first hold can land while the prompt isn't up yet) */
                if (!s_pick_same && (!s_pick_hold || now - s_pick_hold > 1500)) s_pick_hold = now;
            }
            /* farther than 2 or on another level: the route map, not a straight line into a ledge */
            if ((d > 2.0f || fabsf(at.z - me.z) > 0.8f) && !nav_next(me, at, now, &wp)) wp = at;
            if (d > 0.3f) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; }
            else { move.x = move.y = 0; moving = 0; }
            if (!target) { want_yaw = atan2f(at.y - me.y, at.x - me.x); facing_set = 1; }
            if (s_pick_hold && now - s_pick_hold < 900) hold_x = 1;   /* hold X: pick up / swap */
        }
    }
    if (s_solo && now - s_press_t < 250 && (!target || now - s_press_any < 250)) {       /* a panel: face it, hold X, let go, again */
        want_yaw = atan2f(s_press_at.y - me.y, s_press_at.x - me.x); want_pitch = atan2f(s_press_at.z - eye.z, dist2d(s_press_at, me)); facing_set = 1;
        if (target && now - s_press_any < 250 && dist3d(s_press_at, me) < 1.8f && (s_my_sh > 0.25f || now - s_go_t < 300)) target = NULL;      /* the enemy waits: it only takes a look at the switch */
        if (fabsf(wrap(want_yaw - yaw)) < 0.3f && now % 1600 < 1000) hold_x = 1;
    }
    if (s_ob_x && now - s_ob_x < 400 && !s_ob_carry) hold_x = 1;   /* the flag, ball or bomb at its feet: pick it up */

    if (s_solo && !in_vehicle) cell_step(me, target ? target->d : 99.0f, now);
    if (s_solo && now - s_face_t < 250) { target = NULL; want_yaw = atan2f(s_face_at.y - me.y, s_face_at.x - me.x); want_pitch = atan2f(s_face_at.z - eye.z, dist2d(s_face_at, me)); facing_set = 1; }
    s_aim_pt_ok = 0;
    /* ---- facing ---- */
    if (target && !bus && !steer_only && (mode != BOT_REGROUP || target->d < 5.0f)) {
        /* lead: where the target will be when the shot gets there, from both velocities (units per tick) */
        V3 tv = vel_at(target->obj), mv = vel_at(in_vehicle ? object_ptr(vehicle) : mine), at = target->at;
        float lt = SET(S_LEAD) * target->d;
        WSpeed *ws;
        { uint32_t wi, w = in_vehicle ? 0 : current_weapon(mine, &wi);
          s_aim_key = in_vehicle ? MEM32(object_ptr(vehicle)) : w ? MEM32(w) : 0; }
        ws = wspd_get(s_aim_key, 0);
        if (s_newf && !in_vehicle && s_aim_key) {     /* these hit at once: no lead, and no "learned" speed (somebody else's plasma, 0.47 a tick) */
            const char *an = tag_name(s_aim_key);
            if (strstr(an, "beam_rifle") || strstr(an, "sniper_rifle")) { ws = NULL; lt = 0.0f; }
        }
        /* the Scorpion's cannon, measured 2026-12-25: a shell flies 3.33 a tick (the learned speed mixed it with its machine
         * gun's 26.7), from 0.45 above the driver and 0.014 rad higher than the camera looks */
        int wraith = in_vehicle && s_mp && (int16_t)MEM16(mine + 0x1FC) == 0 && strstr(tag_name(MEM32(object_ptr(vehicle))), "wraith") != NULL;
        if (wraith) {
            static uint32_t sh_seen[8]; static int sh_n; uint32_t size, hw, data, q; int j;
            if (pool(0x4ECBD0, &size, &hw, &data)) for (q = 0; q < hw; q++) {
                uint32_t e = data + q * size, o = MEM16(e) && MEM8(e + 3) == 5 ? MEM32(e + 8) : 0, id = ((uint32_t)MEM16(e) << 16) | q; V3 a, v; const char *n; float ux, uy, up;
                if (!o || dist2d(a = v3_at(o + 0x64), eye) > 0.8f || !(n = tag_name(MEM32(o))) || !strstr(n, "mortar")) continue;
                for (j = 0; j < 8; j++) if (sh_seen[j] == id) break;
                if (j < 8) continue;
                sh_seen[sh_n++ & 7] = id; v = vel_at(o); ux = v.x - mv.x; uy = v.y - mv.y; up = atan2f(v.z - mv.z, hypotf(ux, uy)) - pitch;
                if (fabsf(wrap(atan2f(uy, ux) - yaw)) < 0.12f && up > -0.1f && up < 0.4f) {
                    s_shell_up += (up - s_shell_up) * 0.4f;
                    bot_log("[BOT] aim: my shell left %.3f above the look (learned %.3f), target %.1f away\n", up, s_shell_up, target->d);
                }
            }
        }
        int cannon = s_solo && in_vehicle && s_ng_tank == 1;
        if (cannon) {
            float d1 = target->d;
            int q;
            for (q = 0; q < 3; q++) { lt = d1 / 3.33f; at = target->at; at.x += tv.x * lt; at.y += tv.y * lt; at.z += tv.z * lt * 0.5f; d1 = dist3d(at, eye); }
            ws = NULL;
        } else if (wraith || (s_newf && in_vehicle && s_ng_tank == 2)) {      /* a Wraith's shell: 0.667 a tick */
            lt = target->d / 0.667f; at.x += tv.x * lt; at.y += tv.y * lt; ws = NULL;
        } else if (ws && ws->n >= 3 && ws->speed > 0.05f) {
            /* the shot does not take the shooter's speed: where the target will be when it gets there */
            lt = target->d / ws->speed;
            if (lt > 45.0f) lt = 45.0f;
            at.x += tv.x * lt; at.y += tv.y * lt; at.z += tv.z * lt;
        } else {
            at.x += (tv.x - mv.x) * lt; at.y += (tv.y - mv.y) * lt; at.z += (tv.z - mv.z) * lt;
        }
        if (s_solo && in_vehicle && s_ng_tank && target->at.z < eye.z + 2.0f && enemy_kind(target->obj) != EK_BANSHEE) at.z -= 0.35f;     /* a shell: at its feet, the blast does the rest */
        if (wraith || (s_newf && in_vehicle && s_ng_tank == 2)) {      /* measured 2026-12-27: it leaves 0.5 over the eye and s_shell_up above the look (0.06 on the level, 0.20 on a slope: learned from his own shells), 0.667 a tick, and falls 0.00357 a tick a tick */
            float dd = dist2d(at, eye); if (dd > 1.5f) at.z = eye.z + dd * tanf(atan2f(at.z - eye.z - 0.5f + 0.00357f * dd * dd / (2.0f * 0.667f * 0.667f), dd) - s_shell_up);
        }
        s_aim_pt = at; s_aim_pt_ok = 1;
        s_head_aim = 0;
        if (s_solo && !in_vehicle && s_cur_wk >= 0 && target->d > 1.5f && target->d < 30.0f &&
            (s_wk[s_cur_wk].band == 2 || !strcmp(s_wk[s_cur_wk].key, "magnum"))) {      /* a head shot kills once no shield is in the way */
            int ek = enemy_kind(target->obj);
            V3 h;
            if (target != &s_tiny_e && (MEMF(target->obj + 0xF0) <= 0.02f || (s_hurt_unit == target->unit && s_hurt_ms > 800) || ek == EK_GRUNT || ek == EK_JACKAL || ek == EK_SNIPER) && ek != EK_HUNTER && ek != EK_FLOOD && ek != EK_DRONE &&
                head_of(target->obj, &h)) {
                static DWORD said;
                at.x += h.x - target->at.x; at.y += h.y - target->at.y; at.z += h.z - target->at.z; s_head_aim = 1;
                if (now - said > 20000) { said = now; bot_log("[BOT] aim: at the head (%s, %.2f above its middle)\n", s_ek_names[ek], h.z - target->at.z); }
            }
        }
        if (s_solo && !in_vehicle && enemy_kind(target->obj) == EK_HUNTER) hunter_aim(target, now, &at);
        if (!in_vehicle && target->slot >= 0 && target->d > 5.0f && sk_head() > 0 && s_cur_wk >= 0 &&
            (s_wk[s_cur_wk].band == 2 || !strcmp(s_wk[s_cur_wk].key, "magnum")))
            at.z += sk_head();   /* skill: a precision weapon aims toward the head (still on the body) */
        if (ws) {
            /* aim off the point by what its shots are learned to miss by at this distance */
            float ax = at.x - eye.x, ay = at.y - eye.y, az = at.z - eye.z, ad = sqrtf(ax * ax + ay * ay + az * az);
            float rl = sqrtf(ax * ax + ay * ay), cu, cr;
            if (ad > 0.5f && rl > 0.2f) {
                float nx = ax / ad, ny = ay / ad, nz = az / ad, rx = ay / rl, ry = -ax / rl;
                float ux = -ry * nz, uy = rx * nz, uz = ry * nx - rx * ny;
                miss_corr(ws, ad, &cu, &cr);
                /* multiplayer, on foot: no learned correction for the SMG and the plasma rifle. Theirs wandered up to 1.0 to
                 * either side and changed sign from match to match, where the other guns' stay near 0. Without it: 2.4 kills
                 * a death instead of 1.4 (23 matches, half the bots each way, 2026-12-31) */
                s_corr_off = s_mp && !in_vehicle && SPRAYS(s_cur_wk);
                if (s_corr_off) cu = cr = 0;
                at.x += ux * cu + rx * cr; at.y += uy * cu + ry * cr; at.z += uz * cu;
            }
        }
        aim_target = 1;
        float dx = at.x - eye.x, dy = at.y - eye.y, dz = at.z - eye.z;
        want_yaw = atan2f(dy, dx);
        if (cannon) dz -= 0.45f;
        want_pitch = atan2f(dz, sqrtf(dx * dx + dy * dy)) - (cannon ? 0.014f : 0.0f);
        facing_set = 1;
#ifdef H2_BOT_REMOTE
        {
            float h2 = dx * dx + dy * dy;
            s_rm_track = h2 > 0.25f ? clampf((dx * (tv.y - mv.y) - dy * (tv.x - mv.x)) / h2 * 30.0f, -4.0f, 4.0f) : 0;
        }
#endif
    } else if (hidden && !moving && !(in_vehicle && (facing_set || steer_only)) && !(s_mp && steer_only)) {      /* a driver looks where it drives: the view is the steering wheel (Uprising 2026-12-27: every Ghost ended in the wall beside it) */
        /* one it knows about behind cover: face it, ready */
        float dx = hidden->at.x - eye.x, dy = hidden->at.y - eye.y, dz = hidden->at.z - eye.z;
        want_yaw = atan2f(dy, dx);
        want_pitch = atan2f(dz, sqrtf(dx * dx + dy * dy));
        facing_set = 1;
    } else if (!facing_set && !moving && s_mem_on && (now / 4000) % 2 && mem_watch(me, &want_yaw)) {
        facing_set = 1;                                 /* idle: half the time watch where enemies came from before */
    } else if (!facing_set && leader && dl < 3.0f) {
        V3 lf = v3_at(leader + 0x70);                   /* idle near the leader: look where they look */
        if (lf.x != 0 || lf.y != 0) { want_yaw = atan2f(lf.y, lf.x); facing_set = 1; }
    }

    /* ---- cover: shields down (unit +0xF0, a fraction; body +0xEC) with an enemy near: back off along the way it
     * came, still facing and shooting, until the shields are back. Not when the enemy is nearly dead and close. */
    if (!in_vehicle) {
        Enemy *threat = target ? target : hidden;
        float shield = MEMF(mine + 0xF0), body = MEMF(mine + 0xEC);
        if (s_solo) solo_sample(me, shield, body, threat, target != NULL, now);
        if (now - s_crumb_t > 500) {
            s_crumb_t = now;
            if (s_crumb_n == CRUMB_MAX) { memmove(s_crumb, s_crumb + 1, sizeof s_crumb[0] * (CRUMB_MAX - 1)); s_crumb_n--; }
            s_crumb[s_crumb_n++] = me;
        }
        if (s_solo) { s_my_sh = shield; s_my_body = body; solo_stand(me, en, n_en, now); }
        if (threat) {
            float es = MEMF(threat->obj + 0xF0), eb = MEMF(threat->obj + 0xEC);
            int finish = es <= 0.05f && eb < 0.4f && threat->d < 8.0f && !(s_solo && body < 0.7f);
            /* aggressive: surrounded or among weak ones: fight first; cover only at nearly no shields and only when
             * a spot that worked before is there (backing out through a crowd runs into the others) */
            int charge = AGGR && (s_swarm || s_weak_pack) && !s_solo;      /* alone in the campaign a death costs the whole fight: cover in time */
            int spot_ok = charge && mem_cover(me, threat->at, dist2d(me, threat->at)) >= 0;
            float cover_at = AGGR ? (charge ? (spot_ok ? 0.1f : -1.0f) : (s_alone ? 0.25f : 0.12f))
                                  : (s_alone ? 0.5f : SET(S_COVER) + (s_mem_on ? s_adapt_cover : 0.0f));
            if (s_solo) cover_at = s_weak_pack && s_swarm_n < 3 && body > 0.6f ? 0.1f : body < 0.5f ? 0.45f : 0.3f;
            /* on top of it: turning away gets it shot in the back (Cairo's airlock, 2026-12-25): it fights with melee */
            if (s_solo) {
                {   static V3 past[3];
                    static DWORD past_t, calm_t; static int part = -1;
                    if (part != g_h2_ng_bsp) { part = g_h2_ng_bsp; past[0] = past[1] = past[2] = me; s_quiet_ok = 0; }      /* the next part of the level: no way back through its door (Cairo's airlock, 2026-12-28: two minutes at it) */
                    if (!n_en && !hidden) {
                        if (now - past_t > 1000) { past_t = now; past[2] = past[1]; past[1] = past[0]; past[0] = me; if (!calm_t) calm_t = now; }
                        if (calm_t && dist3d(past[0], me) > 8.0f) { past[0] = past[1] = past[2] = me; }      /* put somewhere else */
                    } else if (calm_t) { s_quiet = dist3d(past[2], me) < 12.0f && past[2].x != 0 ? past[2] : past[0]; s_quiet_ok = 1; calm_t = 0; }
                }
                s_strong = s_drones = 0;
                for (i = 0; i < n_en; i++) {
                    int ek = enemy_kind(en[i].obj);
                    if (ek == EK_DRONE) s_drones++;
                    if (en[i].d < 9.0f && (ek == EK_ELITE || ek == EK_SWORD || ek == EK_BRUTE || ek == EK_HUNTER)) s_strong++;
                }
                if (s_strong >= 2 && cover_at < 0.7f) s_back_solo = cover_at = 0.7f; else if (s_stand > 0 && cover_at < 0.55f) s_back_solo = cover_at = 0.55f; else s_back_solo = 0.0f;      /* two or more of them: out of their fire early, so they come one by one */
            }
            if (s_solo && target && target->d < 4.5f && enemy_kind(target->obj) == EK_HUNTER && target->los == 1) { cover_at = -1.0f; s_retreat = 0; }      /* round it: running shows it the back */
            if (s_solo && target && target->d < (s_strong < 2 ? 2.2f : 1.2f) && enemy_kind(target->obj) != EK_HUNTER && (s_strong < 2 || es < 0.1f)) { cover_at = -1.0f; s_retreat = 0; }
#ifdef H2_BOT_REMOTE
            /* 2026-12-23, a person against it on a real 360: turned its back for cover and was shot down (80% of the
             * last 4 s facing away). Within 7 it fights on */
            if (threat->d < 7.0f) { cover_at = -1.0f; if (s_retreat) s_retreat = 0; }
#endif
            if (s_solo && target && target->d < 4.5f && !s_strong && s_swarm_n < 4 && body > 0.35f) {     /* a weak one this near is down in a blow: walking off gets it shot all the way (Metropolis' tunnel end) */
                int wk = enemy_kind(target->obj);
                if (wk == EK_GRUNT || wk == EK_JACKAL || wk == EK_SNIPER) { cover_at = -1.0f; s_retreat = 0; }
            }
            if (s_solo && (s_dash || (s_maus_hunt && now - s_maus_hunt < 500 && me.y < -176.6f && me.z > -8.3f))) { cover_at = -1.0f; s_retreat = 0; }
            if (s_solo && target && target->d < (n_en > 4 ? 3.5f : 7.0f) && target->los == 1 && enemy_kind(target->obj) == EK_FLOOD && !flood_bomb(target->obj) && sword_has(mine)) { cover_at = -1.0f; s_retreat = 0; }      /* the Flood run faster than it backs off, and one lunge is the end of each: stand */
            if (s_retreat && charge && !spot_ok && !finish) {
                static DWORD said;
                s_retreat = 0;
                if (now - said > 3000) { said = now; bot_log("[BOT] surrounded, no cover spot (%d near): fighting through\n", s_swarm_n); }
            }
            if (!s_retreat && shield < cover_at && !finish && !(s_ob_carry && s_ob_urgent)) {
                s_retreat = 1;
                bot_log("[BOT] shields %.2f body %.2f, enemy at %.1f (shield %.2f body %.2f): taking cover\n", shield, body,
                        threat->d, es, eb);
            } else if (s_retreat && finish) {
                s_retreat = 0;
                bot_log("[BOT] enemy nearly dead (shield %.2f body %.2f) at %.1f: pushing\n", es, eb, threat->d);
            }
            s_enemy_seen = now;
        }
        else if (s_solo && shield < 0.3f && s_unseen_hit && now - s_unseen_hit < 2000) {
            if (!s_retreat) { s_retreat = 1; bot_log("[BOT] shields %.2f body %.2f, shot by something not in view: back the way it came\n", shield, body); }
            s_enemy_seen = now;
        }
        if (s_solo) {
            static float was = 1.0f;
            if (shield < was - 0.02f) s_unseen_hit = now;
            was = shield;
        }
        if (s_retreat && (shield > (s_solo && s_back_solo > 0 ? s_back_solo + 0.15f : BACK_SHIELD) || (now - s_enemy_seen > (AGGR ? 2500u : 4000u) && shield > (AGGR ? 0.45f : 0.7f)) || now - s_enemy_seen > 9000)) {
            s_retreat = 0;
            if (shield > BACK_SHIELD && !s_alone) mem_spot(SPOT_COVER, me);   /* it hid here and came back: a good spot */
            bot_log("[BOT] shields %.2f: back in\n", shield);
        }
        if (s_retreat && s_ob_carry && s_ob_urgent) s_retreat = 0;   /* carrying: no gun, and the way it came leads back to them */
        if (s_retreat) {
            /* the newest of its own past positions that is farther from the enemy than it is now */
            V3 to = me;
            int found = 0;
            float now_d = threat ? dist2d(me, threat->at) : 0;
            if (s_solo && solo_cover(me, mine_idx, en, n_en, now, &to)) {
                V3 wp;
                found = 1;
                if (dist2d(me, to) > 0.5f && nav_next(me, to, now, &wp)) to = wp;
            }
            /* a cover spot that worked before beats the way it came */
            if (threat && !found) {
                int c = mem_cover(me, threat->at, now_d);
                if (c >= 0) {
                    static DWORD said;
                    V3 wp;
                    to = v3(s_spots[c].x, s_spots[c].y, s_spots[c].z); found = 1;
                    if (nav_next(me, to, now, &wp)) to = wp;
                    if (now - said > 4000) { said = now; bot_log("[BOT] taking cover at a spot that worked before (%.1f %.1f, %d times)\n", s_spots[c].x, s_spots[c].y, s_spots[c].count); }
                }
            }
            for (i = s_crumb_n - 1; i >= 0 && threat && !found; i--)
                if (dist2d(s_crumb[i], threat->at) > now_d + (s_solo ? 6.0f : 3.0f)) {
                    V3 wp;
                    to = s_crumb[i]; found = 1;
                    if (s_solo && nav_next(me, to, now, &wp)) to = wp;      /* round the corners, not into them */
                    break;
                }
            for (i = s_crumb_n - 1; i >= 0 && !threat && s_solo && !found; i--)
                if (dist2d(s_crumb[i], me) > 5.0f) { V3 wp; to = s_crumb[i]; found = 1; if (nav_next(me, to, now, &wp)) to = wp; }
            if (!found && threat) { to.x = me.x - (threat->at.x - me.x); to.y = me.y - (threat->at.y - me.y); }
            move.x = to.x - me.x; move.y = to.y - me.y;
            moving = (move.x * move.x + move.y * move.y) > 0.04f;
        }
    }

    /* the other player stands on a lift platform: get on too (2026-12-07 The Arbiter: Captain stood on the
     * hanger_lift pressing the switch and it would not go while Chief waited 4 away; co-op lifts go with everyone on) */
    if (!in_vehicle && leader && s_mode != BOT_LEAD && !s_retreat) {
        V3 opos = v3_at(leader + 0x30), pp;
        if (lift_platform(opos, 4.0f, &pp) != NONE_IDX && fabsf(pp.z - opos.z) < 1.5f && dist2d(opos, pp) < 2.2f &&
            fabsf(me.z - pp.z) < 2.0f && dist2d(me, pp) < 15.0f) {
            static DWORD said;
            if (dist2d(me, pp) > 0.9f) { move.x = pp.x - me.x; move.y = pp.y - me.y; moving = 1; }
            else { move.x = move.y = 0; moving = 0; }
            if (now - said > 4000) {
                said = now;
                bot_log("[BOT] lift: the other player is on the platform (%.1f %.1f %.1f): %s\n", pp.x, pp.y, pp.z,
                        dist2d(me, pp) > 0.9f ? "getting on" : "on it, staying");
            }
        }
    }

    /* ---- the plasma sword (energy_blade) is a melee weapon (the user, 2026-12-06 on The Arbiter): in hand, it is
     * not fired like a gun; it attacks with melee (B), at the distance fight_melee learns for it ---- */
    if (!in_vehicle) {
        uint32_t widx_s, ws = current_weapon(mine, &widx_s);
        static int was_sword;
        sword = ws && strstr(tag_name(MEM32(ws)), "energy_blade") != NULL;
        if (sword && !was_sword) bot_log("[BOT] sword: the plasma sword is a melee weapon: melee with it, no trigger\n");
        was_sword = sword;
        s_only_sword = 0;
        if (s_solo && sword) {      /* nothing else left to fight with */
            int k; uint32_t oo;
            s_only_sword = 1;
            for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4); if (o != NONE_IDX && (oo = object_ptr(o)) && !sword_in(oo) && weapon_rounds(oo) > 0) s_only_sword = 0; }
        }
    }

    /* ---- out of the other player's line of fire while there is a fight (any enemy about), not only with a target
     * of its own: in their aim line (within 1.6 of it, 0.3-30 ahead of them) it steps straight out to the side it
     * is on; a walk whose next 1.5 would cross the line goes round behind them when close (under 10 ahead), else
     * along the line without closing in. 2026-12-05: the bots walked in front of each other while shooting (the
     * old side push was added to an unscaled walk and got lost). ---- */
    if (!in_vehicle && !s_retreat && SET(S_LANE) != 0 && leader && lead_vehicle == NONE_IDX && (n_en > 0 || hidden)
        && now - s_lift_t > 500) {   /* not while going to / riding a lift (auto115: stepped away from the switch) */
        static DWORD lane_log;
        V3 lf = v3_at(leader + 0x15C), lane_keep = move;
        int lane_keep_moving = moving;
        float fl = sqrtf(lf.x * lf.x + lf.y * lf.y);
        if (fl > 0.2f) {
            float fx = lf.x / fl, fy = lf.y / fl, vx = me.x - lead.x, vy = me.y - lead.y;
            float t = vx * fx + vy * fy, lat = vx * -fy + vy * fx, side = lat >= 0 ? 1.0f : -1.0f;
            float mlen = sqrtf(move.x * move.x + move.y * move.y);
            const char *why = NULL;
            if (t > 0.3f && t < 30.0f && fabsf(lat) < 1.6f) {
                move.x = -fy * side * 2.0f + (mlen > 0.01f && moving == 1 ? move.x / mlen * 0.4f : 0);
                move.y = fx * side * 2.0f + (mlen > 0.01f && moving == 1 ? move.y / mlen * 0.4f : 0);
                moving = 1; lane_now = 1; why = "in their line of fire: stepping out";
            } else if (moving == 1 && mlen > 0.01f) {
                float mx = move.x / mlen, my = move.y / mlen, nx = vx + mx * 1.5f, ny = vy + my * 1.5f;
                float t2 = nx * fx + ny * fy, lat2 = nx * -fy + ny * fx;
                if (t2 > 0.3f && t2 < 30.0f && (fabsf(lat2) < 1.6f || (lat2 >= 0) != (lat >= 0))) {
                    if (t > 0.3f && t < 10.0f && (lat2 >= 0) != (lat >= 0)) {
                        move.x = lead.x - fx * 2.0f - me.x; move.y = lead.y - fy * 2.0f - me.y;
                        why = "its way crosses their line of fire: going round behind them";
                    } else {
                        float in = mx * -fy * side + my * fx * side;   /* < 0: toward the line */
                        if (in < 0) { mx -= -fy * side * in; my -= fx * side * in; }
                        move.x = mx; move.y = my;
                        why = "its way crosses their line of fire: keeping out of it";
                    }
                    lane_now = 1;
                }
            }
            /* not off a ledge: where the step goes, players only stood lower down (on The Arbiter's walkway the
             * side-step walked it off the edge, auto110; the walkway is an object floor the floor probe can't see) */
            if (why && s_mem_on && s_nav_n > 0) {
                float ml = sqrtf(move.x * move.x + move.y * move.y);
                if (ml > 0.01f) {
                    V3 sp = v3(me.x + move.x / ml * 1.2f, me.y + move.y / ml * 1.2f, me.z);
                    if (nav_find(sp, 1.0f, 0.6f) < 0 && nav_find(v3(sp.x, sp.y, me.z - 1.5f), 1.5f, 1.0f) >= 0) {
                        move = lane_keep; moving = lane_keep_moving; lane_now = 0;
                        if (now - lane_log > 3000) { lane_log = now; bot_log("[BOT] lane: the step out would go off a ledge here: staying on it\n"); }
                        why = NULL;
                    }
                }
            }
            if (why && now - lane_log > 3000) { lane_log = now; bot_log("[BOT] lane: %s (%.1f ahead of them, %.1f to the side)\n", why, t, lat); }
        }
    }
    if (!in_vehicle && target && !s_retreat) {
        int lane_moved = lane_now;
        if (s_solo && s_push_t && now - s_push_t < 60000 && s_push_hard && !moving) {      /* a run doesn't turn into side-steps: on, by the last way known or straight */
            static DWORD said; V3 wp = s_push_at; int nr = ng_on() ? ng_next(me, s_push_at, now, &wp) : -1;
            if (now - said > 1500) { said = now; bot_log("[BOT] running: stood still (goal %d, dash %d, stand %.0f, way %d, near %d, at %.1f %.1f %.1f): on\n", cap_have, s_dash, s_stand, nr, ng_near(me, 1.5f, 0.7f), me.x, me.y, me.z); }
            move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1;
        }
        if (!lane_moved && SET(S_STRAFE) != 0 && !moving) {
            static float jit = 1.0f;   /* a high skill: side-steps at uneven times (harder to track) */
            if (now - s_strafe_t > (DWORD)(SET(S_STRAFE_T) * sk_strafe() * jit * 1000)) {
                s_strafe_t = now; s_strafe_dir = -s_strafe_dir;
                jit = DMK && s_skill > 0.6f ? 0.7f + 0.6f * (float)rand() / RAND_MAX : 1.0f;
            }
            move.x = -sinf(yaw) * s_strafe_dir * 0.5f; move.y = cosf(yaw) * s_strafe_dir * 0.5f;
            moving = 2;                                     /* a side-step: not a walk that can get stuck */
        }
    }

    if (s_solo && !in_vehicle && ng_on()) {
        V3 land;
        static DWORD said;
        if (now - s_cross_t > 400 && ng_air(me, vel_at(mine), now, &land)) {
            s_slow_t = 0;
            move.x = land.x - me.x; move.y = land.y - me.y; moving = 1;
            if (now - said > 3000) { said = now; bot_log("[BOT] falling at %.1f %.1f %.1f: steering for the floor at %.1f %.1f %.1f\n", me.x, me.y, me.z, land.x, land.y, land.z); }
        }
    }
    memset(s_out_stick, 0, sizeof s_out_stick);
    if (in_vehicle && (vehicle == s_drive_idx || bus)) s_out_stick[1] = stick(s_drive_throttle);   /* driving: throttle */
    s_out_buttons = 0; s_out_analog = 0;

    static DWORD s_ride_z_t;      /* carried up or down at an even pace: a lift (The Arbiter, 2026-12-28: his own grenade, twice from full health) */
    {
        static DWORD t; static float z0, dz0; float dz;
        if (now - t >= 250) {
            dz = (me.z - z0) * 250.0f / (now - t);
            if (s_solo && !in_vehicle && now - t < 600 && fabsf(dz) > 0.1f && fabsf(dz) < 1.0f && fabsf(dz - dz0) < 0.06f && !(ng_on() && ng_near(me, 0.6f, 0.3f) >= 0)) s_ride_z_t = now;      /* a ramp of the floor map is no lift (Oracle's control room: six grenades held on its ramps) */
            dz0 = dz; z0 = me.z; t = now;
        }
    }
    /* ---- grenades: thrown in an arc at a cluster or at one behind cover, not near the leader ---- */
    if (!in_vehicle && now >= s_throw_until) {
        Enemy *g = hidden && (!target || hidden->d < target->d + 3) ? hidden : target;
        int counts = (int8_t)MEM8(mine + 0x23E) + (int8_t)MEM8(mine + 0x23F);
        if (g && counts > 0 && g->d > SET(S_GMIN) && g->d < SET(S_GMAX) &&
            now - s_grenade_t > (DWORD)(SET(S_GEVERY) * sk_grenade() * 1000) && (!leader || dist3d(lead, g->at) > 5.0f)) {
            int nearby = 0;
            for (i = 0; i < n_en; i++) if (&en[i] != g && dist3d(en[i].at, g->at) < 3.0f) nearby++;
            /* behind cover or unseen: indoors it can bounce back, so only far off; any friendly near: none */
            const char *why = g->los != 1 && g->d < 9.0f ? "behind cover and close (it could bounce back)" :
                              grenade_unsafe(my_team, mine, eye, g->at, 7.0f, leader ? &lead : NULL);
            static DWORD said;
            if (!why && s_solo && now - s_ride_z_t < 700) why = "on a moving lift (it lands beside him)";
            if (why && (nearby >= 1 || g->los == 1) && now - said > 5000) { said = now; bot_log("[BOT] grenade held: %s\n", why); }
            int dm_st = s_mp && g->slot >= 0 && g->slot < DM_P ? s_dk[g->slot].style : 0;
            if (!why && ((s_solo && g->los == 1 && g->d > 4.5f && (enemy_kind(g->obj) == EK_ELITE || (s_hurt_unit == g->unit && s_hurt_ms > 1000))) || nearby >= 1 || (g->los == 1 && g->d > 9.0f) || (dm_st == 1 && g->los == 1 && g->d > 6.0f) ||
                         (dm_st == 2 && g->los == 0 && g->d > 9.0f && g->d < 25.0f))) {   /* a group, a far one in view, a rusher coming, a camper's spot */
                s_throw_until = now + 2500; s_throw_press = 0; s_grenade_t = now; s_throw_count = counts;
                s_throw_at = g->at;
                bot_log("[BOT] grenade at %.1f (%d more near it, %s)\n", g->d, nearby, g->los == 0 ? "behind cover" : "in view");
            }
        }
    }
    if (now < s_throw_until) {
        V3 at = s_throw_at;
        float dx = at.x - eye.x, dy = at.y - eye.y, dz = at.z - eye.z, h = sqrtf(dx * dx + dy * dy);
        want_yaw = atan2f(dy, dx);
        want_pitch = atan2f(dz, h) + SET(S_GARC) * h;
        facing_set = 1;
    }

    proj_watch(eye, fwd, now);
#ifdef H2_BOT_REMOTE
    if (!target && hidden && now >= s_throw_until && (s_retreat || hidden->d < 8.0f)) {   /* close or backing off: eyes on them, whatever the feet do */
        want_yaw = atan2f(hidden->at.y - eye.y, hidden->at.x - eye.x);
        want_pitch = hidden->slot >= 0 && hidden->slot < DM_P && s_dk[hidden->slot].src != 1 ? 0 : atan2f(hidden->at.z - eye.z, dist2d(hidden->at, eye));
        facing_set = 1;
    } else if (!facing_set && moving && (move.x * move.x + move.y * move.y) > 0.04f) {    /* walking: looks where it goes */
        want_yaw = atan2f(move.y, move.x); want_pitch = 0; facing_set = 1;
    }
#endif

    /* ---- look: proportional turn ---- */
    if (s_solo && !target && now - s_press_t < 250 && dist3d(s_press_at, me) < 2.2f) {      /* the panel it is pressing, whoever is remembered behind it */
        want_yaw = atan2f(s_press_at.y - me.y, s_press_at.x - me.x); want_pitch = atan2f(s_press_at.z - eye.z, dist2d(s_press_at, me)); facing_set = 1;
    }
    if (s_solo && now - s_cut_t < 250) { want_yaw = atan2f(s_cut_at.y - me.y, s_cut_at.x - me.x); want_pitch = atan2f(s_cut_at.z - eye.z, dist2d(s_cut_at, me)); facing_set = 1; }      /* the cable it is cutting */
    if (s_solo && now - s_pane_t < 250) { want_yaw = atan2f(s_pane_out.y - me.y, s_pane_out.x - me.x); want_pitch = 0.0f; facing_set = 1; }      /* the glass it is breaking */
    yerr = wrap(want_yaw - yaw);
    perr = want_pitch - pitch;
    if (facing_set) {
        /* small errors still get past the stick's dead zone (about a quarter of the throw) */
        float sx = -yerr / (SET(S_TURNY) * sk_turn()), sy = perr / (SET(S_TURNP) * sk_turn());
        if (fabsf(yerr) > 0.02f && fabsf(sx) < 0.3f) sx = sx < 0 ? -0.3f : 0.3f;
        if (fabsf(perr) > 0.03f && fabsf(sy) < 0.3f) sy = sy < 0 ? -0.3f : 0.3f;
        {
            /* a moving target: add the stick that turns at the rate its bearing changes, from a turn speed measured
             * on its own turns (rad/s for a full stick, on foot and in a vehicle apart). Without it the turn only
             * answers the error, so it trails anything crossing. 2026-12-05: 8-20 degrees behind on average. */
            static float g[2], ffw, prev_want, prev_yaw, prev_sx;
            static int gn[2];
            static DWORD ff_t, g_t;
            static uint32_t ff_unit = 0xFFFFFFFFu;
            int vi = in_vehicle ? 1 : 0;
            if (g_t && now - g_t >= 10 && now - g_t < 200 && fabsf(prev_sx) > 0.35f && fabsf(prev_sx) < 0.95f) {
                float rate = wrap(yaw - prev_yaw) * 1000.0f / (float)(now - g_t), gs = -rate / prev_sx;
                if (gs > 0.3f && gs < 30.0f) {
                    g[vi] = gn[vi] ? g[vi] * 0.9f + gs * 0.1f : gs;
                    if (++gn[vi] == 30) bot_log("[BOT] aim: turns %.2f rad/s at a full stick (%s)\n", g[vi], vi ? "in a vehicle" : "on foot");
                }
            }
            if (aim_target && target && target->unit == ff_unit && now - ff_t >= 10 && now - ff_t < 200)
                ffw = ffw * 0.6f + wrap(want_yaw - prev_want) * 1000.0f / (float)(now - ff_t) * 0.4f;
            else if (!aim_target || !target || target->unit != ff_unit) ffw = 0;
            ff_unit = aim_target && target ? target->unit : 0xFFFFFFFFu; prev_want = want_yaw; ff_t = now;
            if (aim_target && gn[vi] >= 30 && g[vi] > 0.3f) {
                float ff = -ffw / g[vi];
                if (ff > 0.6f) ff = 0.6f;
                if (ff < -0.6f) ff = -0.6f;
                sx += ff;
                if (sx > 1.0f) sx = 1.0f;
                if (sx < -1.0f) sx = -1.0f;
            }
            if (s_solo && !in_vehicle) {      /* the same up and down: fliers and jumpers */
                static float gp, ffp, pw, pp, psy;
                static int gpn;
                static DWORD pt;
                static uint32_t pu = 0xFFFFFFFFu;
                uint32_t un = aim_target && target ? target->unit : 0xFFFFFFFFu;
                float dt = (float)(now - pt) / 1000.0f;
                if (dt >= 0.01f && dt < 0.2f) {
                    if (fabsf(psy) > 0.35f && fabsf(psy) < 0.95f) {
                        float gs = (pitch - pp) / dt / psy;
                        if (gs > 0.3f && gs < 30.0f) { gp = gpn ? gp * 0.9f + gs * 0.1f : gs; if (++gpn == 30) bot_log("[BOT] aim: %.2f rad/s up and down at a full stick\n", gp); }
                    }
                    if (un != 0xFFFFFFFFu && un == pu) ffp = ffp * 0.6f + (want_pitch - pw) / dt * 0.4f;
                    else ffp = 0;
                } else ffp = 0;
                if (gpn >= 30 && un != 0xFFFFFFFFu) { float ff = ffp / gp; sy += ff > 0.6f ? 0.6f : ff < -0.6f ? -0.6f : ff; }
                if (sy > 1.0f) sy = 1.0f;
                if (sy < -1.0f) sy = -1.0f;
                pw = want_pitch; pp = pitch; psy = sy; pt = now; pu = un;
            }
            if (s_mp && !in_vehicle) {      /* the gun climbs as it fires and a small error is within the stick's dead zone: what stays wrong adds up until it moves */
                static float ip;
                static DWORD it;
                static uint32_t iu = 0xFFFFFFFFu;
                uint32_t un = aim_target && target ? target->unit : 0xFFFFFFFFu;
                float dt = (float)(now - it) / 1000.0f;
                if (un == 0xFFFFFFFFu || un != iu || dt > 0.2f) ip = 0;
                else if (dt > 0 && fabsf(perr) < 0.3f) { if (perr * ip < 0 && fabsf(perr) > 0.02f) ip *= 0.8f; ip = clampf(ip + perr * dt * 14.0f, -0.6f, 0.6f); }
                if (un != 0xFFFFFFFFu) sy = clampf(sy + ip, -1.0f, 1.0f);
                it = now; iu = un;
            }
            prev_yaw = yaw; prev_sx = sx; g_t = now;
        }
        if (s_solo && in_vehicle && object_ptr(vehicle)) vturn(MEM32(object_ptr(vehicle)), aim_target && target ? target->unit : NONE_IDX, yaw, pitch, want_yaw, want_pitch, &sx, &sy, now);
#ifdef H2_BOT_REMOTE
        remote_look(yerr, perr, aim_target && target ? s_rm_track : 0, &sx, &sy, now);
        if (target) {
            static DWORD said;
            if (now - said >= 200) {
                said = now;
                bot_log("[BOT] fa: d %.1f err %.0f %.0f track %.0f stick %.2f %.2f aimt %d throw %d react %d unit %X\n", target->d, yerr * 57.3f, perr * 57.3f,
                        s_rm_track * 57.3f, sx, sy, aim_target, now < s_throw_until, now < s_react_until, (unsigned)target->unit);
            }
        }
#endif
        s_out_stick[2] = stick(sx);
        s_out_stick[3] = stick(sy);
    }
    if (now < s_throw_until && !s_throw_press && fabsf(yerr) < 0.12f && fabsf(perr) < 0.10f) s_throw_press = now;
    if (s_throw_press && now - s_throw_press < 250) s_out_analog |= 0x40;   /* left trigger: grenade */
    if (s_throw_press && now - s_throw_press >= 900) {                     /* the count drops once it is out */
        int left = (int8_t)MEM8(mine + 0x23E) + (int8_t)MEM8(mine + 0x23F);
        bot_log("[BOT] grenade %s (%d left)\n", left < s_throw_count ? "thrown" : "NOT thrown", left);
        s_throw_until = 0; s_throw_press = 0;
    } else if (s_throw_until && now >= s_throw_until && !s_throw_press) {
        bot_log("[BOT] grenade given up: could not line up (yaw err %.2f, pitch err %.2f)\n", yerr, perr);
        s_throw_until = 0;
    }

    /* ---- playbook (2026-12-06): away from a grenade; back off from a Hunter within 7 or a sword Elite within 6
     * (both kill up close); the aim stays on the target, only the walk changes ---- */
    if (!in_vehicle) {
        V3 away;
        static DWORD keep_log;
        if (grenade_near(me, now, &away)) { move = away; moving = 1; }
        else if (target && target->los == 1) {
            int k = enemy_kind(target->obj);
            if (s_solo && k == EK_HUNTER) { if (hunter_dance(me, mine, target, en, n_en, now, &move)) moving = 1; }
            else if ((k == EK_HUNTER && target->d < 7.0f) || ((k == EK_SWORD || (s_solo && k == EK_FLOOD && ((holds_sword(target->obj) && !sword_has(mine)) || holds_deadly(target->obj)))) && target->d < 6.0f)) {
                move.x = me.x - target->at.x; move.y = me.y - target->at.y;
                /* sideways a little too, so it does not back into the wall behind */
                move.x += -move.y * 0.4f * s_strafe_dir; move.y += move.x * 0.4f * s_strafe_dir;
                moving = 1;
                if (now - keep_log > 3000) { keep_log = now; bot_log("[BOT] %s %.1f away: backing off\n", s_ek_names[k], target->d); }
            }
        }
    }
#if 1   /* every bot: does nothing on a map without a .nav file */
    if (s_jp >= 0 && s_jp < s_jl_n && !in_vehicle) jump_step(me, target && target->los == 1, now, &move, &moving);
#endif
    /* ---- move: world direction into the stick, relative to where the view faces ---- */
#ifdef H2_BOT_REMOTE
    {
        static V3 p0; static DWORD t0;
        if (now - t0 >= 100) {
            float v = t0 && now - t0 < 400 ? dist2d(me, p0) * 1000.0f / (now - t0) : 0;
            s_edge_ahead = 0.8f + (v > 3.0f ? 3.0f : v) * 0.2f; p0 = me; t0 = now;
        }
    }
    /* not off a learned route: a player walked there, and beside it may be nothing */
    if (moving && !in_vehicle && s_mem_on && now >= s_unstick_until && !s_route_used) mem_steer(&move, me, lead, leader != 0, now);
#else
    /* multiplayer: not off a learned route (2026-12-23 Ivory Tower: a stuck spot beside the route to the flag turned the bot
     * back for whole matches, 24 times at one spot); a link that really sticks is dropped by nav_edge_fail */
    if (moving && !in_vehicle && s_mem_on && now >= s_unstick_until && !((s_nav_fixed || DMK) && s_route_used)) mem_steer(&move, me, lead, leader != 0, now);
#endif
    static V3 pin_p; static DWORD pin_t, pin_seen, pin_until;
    int mv0 = moving; V3 mv0v = move;
    if (s_solo && !in_vehicle && vault_step(me, now, &move)) moving = 1;
    else if (s_solo && !in_vehicle && ride_hold(me, now, target != 0, &move, &moving)) ;
    else if (s_solo && !in_vehicle && !target) step_walk(me, now, &move, &moving);
    else if (s_solo && !in_vehicle && sword && now >= pin_until && target && target->los == 1 && target->d < (s_push_t ? 1.6f : s_my_sh > 0.3f ? 6.0f : 3.5f) && fabsf(target->at.z - me.z) < 1.2f && enemy_kind(target->obj) != EK_HUNTER) {
        move.x = target->at.x - me.x; move.y = target->at.y - me.y; moving = 1;      /* at it: one lunge kills, standing off gets shot */
        s_unstick_until = 0; s_stuck_t = now;
        if (dist2d(me, pin_p) > 0.4f || now - pin_seen > 500) { pin_p = me; pin_t = now; }
        else if (now - pin_t > 1500 && target->d > 1.2f) pin_until = now + 4000;      /* a pillar between: by the route instead */
        pin_seen = now;
    }
    else if (s_solo && !in_vehicle && s_only_sword && !s_push_t && target && target->d < 25.0f && s_my_sh > 0.5f && enemy_kind(target->obj) != EK_HUNTER) {
        V3 wp;      /* no rounds left: waiting at a distance does nothing (The Arbiter's bottling room, a minute long): to it by the floor map */
        if (ng_next(me, target->at, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; }
    }
    else if (s_solo && !in_vehicle && now < s_solo_in && !s_push_t && !s_heavy && target && target->d > 5.0f && target->d < 25.0f && s_my_sh > 0.5f && enemy_kind(target->obj) != EK_HUNTER) {
        V3 wp; static DWORD said;      /* his shots end in something between them: round it by the floor map, not a dance at a pit's rim with magazine after magazine (Cairo's second hangar, 2026-12-28) */
        if (ng_on() && ng_next(me, target->at, now, &wp) == 1) {
            move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1;
            if (now - said > 5000) { said = now; bot_log("[BOT] fight: to it by the floor map, %.1f away\n", target->d); }
        }
    }
    if (s_solo && !in_vehicle) {
        V3 lt;
        int lk = lift_step(me, target && target->los == 1 && target->d < 9.0f, now, &lt);
        if (lk) {
            s_cross_t = now; s_rim_t = 0; s_probe_off_until = now + 400; s_unstick_until = 0; s_stuck_t = now;
            if (lk == 1) { move.x = lt.x - me.x; move.y = lt.y - me.y; moving = 1; }
            else if (lk == 3) moving = 0;
        }
        s_has_sword = sword_has(mine);
        lk = cable_step(me, target && target->los == 1 && target->d < 5.0f, n_en > 2 || (target && target->los == 1), now, &lt);
        if (lk) {
            s_rim_t = 0; if (!ng_on()) s_cross_t = now; s_probe_off_until = now + 400;
            move.x = lt.x - me.x; move.y = lt.y - me.y; moving = dist2d(lt, me) > 0.1f ? lk == 4 ? 2 : 1 : 0;
            if (lk == 4) { s_unstick_until = 0; s_stuck_t = now; }
            if (lk == 2) {
                uint32_t swi;
                s_solo_swap = now + 2000; s_unstick_until = 0; s_stuck_t = now;
                if (now - s_cut_shoot > 250 && sword_in(current_weapon(mine, &swi)) && fabsf(wrap(want_yaw - yaw)) < 0.3f && now - s_melee_press > 1100) { static int alt; s_melee_press = now; s_lunge_t = (alt = !alt) ? now : 0; }
            }
        }
        lk = pane_step(me, n_en, now, &lt);
        if (lk) {
            s_rim_t = 0; s_probe_off_until = now + 400; s_unstick_until = 0; s_stuck_t = now;
            move.x = lt.x - me.x; move.y = lt.y - me.y; moving = lk != 3;
            if (lk == 2 && (!s_melee_press || now - s_melee_press > 1000)) s_melee_press = now;
        }
    }
    if (s_solo && !in_vehicle && s_push_t && s_fly_k >= 0 && dist2d(me, s_push_at) < 24.0f) {      /* the last dash: nothing stops it */
        V3 wp;
        if (ng_next(me, s_push_at, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; }
    }
    if (s_solo && target && !in_vehicle && target->los == 1 && target->d < 8.0f && target->d > 1.2f && fabsf(target->at.z - me.z) < 2.5f && enemy_kind(target->obj) == EK_FLOOD && !flood_bomb(target->obj) &&
        now - s_cross_t > 400 && now - s_go_t > 400 && !s_push_t && now - s_cut_t > 400) {      /* sword out against the Flood: at them */
        uint32_t swi; int guns = 0;
        for (i = 0; i < n_en; i++) if (en[i].los == 1 && en[i].d > 5.0f && enemy_kind(en[i].obj) != EK_FLOOD) guns++;      /* others shooting from farther: let it come */
        if ((!guns || target->d < 3.0f) && sword_in(current_weapon(mine, &swi))) { move.x = target->at.x - me.x; move.y = target->at.y - me.y; moving = 1; s_unstick_until = 0; }
    }
    if (s_solo && !in_vehicle && now - s_cross_t > 400 && now - s_go_t > 400 && now - s_cut_t > 400) {      /* a Flood carrier near: back from it, shooting */
        int b = -1; static DWORD said;
        for (i = 0; i < n_en; i++) if (en[i].d < 5.0f && en[i].los == 1 && fabsf(en[i].at.z - me.z) < 2.5f && flood_bomb(en[i].obj) && (b < 0 || en[i].d < en[b].d)) b = i;
        uint32_t twi;
        if (b < 0 && target == &s_tiny_e && target->d < 4.0f && !sword_in(current_weapon(mine, &twi))) {      /* shooting on the way back from the little ones: they burst on what they reach */
            move.x = me.x - target->at.x; move.y = me.y - target->at.y; moving = 1; s_unstick_until = 0;
        }
        if (b >= 0) {
            move.x = me.x - en[b].at.x; move.y = me.y - en[b].at.y; moving = 1; s_unstick_until = 0;
            if (now - said > 8000) { said = now; bot_log("[BOT] fight: a Flood carrier %.1f away: backing off\n", en[b].d); }
        }
    }
    if (s_solo && !in_vehicle && ng_on() && target && target->los == 1 && target->d < 5.5f && enemy_kind(target->obj) == EK_BRUTE && fabsf(target->at.z - me.z) < 2.0f && now - s_cross_t > 400 && now - s_go_t > 400) {
        uint32_t bwi, bw = current_weapon(mine, &bwi);      /* a Brute coming on: shooting on the way back from it, to where the others are not */
        if (bw && !sword_in(bw) && weapon_rounds(bw) > 0 && now >= s_lip_until) {
            float bs = -1e9f; int bk = -1, k; static DWORD said;
            for (k = 0; k < 12; k++) {
                float a = k * 0.5235988f, m = 9.0f; V3 q = v3(me.x + cosf(a) * 2.0f, me.y + sinf(a) * 2.0f, me.z);
                if (ng_near(q, 0.6f, 0.9f) < 0 || ng_near(v3(me.x + cosf(a), me.y + sinf(a), me.z), 0.6f, 0.7f) < 0) continue;
                for (i = 0; i < n_en; i++) if (en[i].d < 12.0f && dist2d(en[i].at, q) < m) m = dist2d(en[i].at, q);
                m += 0.5f * dist2d(target->at, q);
                if (m > bs) { bs = m; bk = k; }
            }
            if (bk >= 0) {
                move.x = cosf(bk * 0.5235988f); move.y = sinf(bk * 0.5235988f); moving = 1; s_unstick_until = 0;
                if (now - said > 8000) { said = now; bot_log("[BOT] fight: a Brute %.1f away: shooting on the way back\n", target->d); }
            }
        }
    }
    if (s_solo && !in_vehicle && target && now < s_lip_until && ng_on() && MEMF(mine + 0xF0) > 0.4f) {      /* the edge of a step between them (Gravemind's first hall, 2026-12-29: 4 min of shots into it): up to where it stands */
        V3 wp;
        if (target->d > 1.6f && ng_next(me, target->at, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
    }
    if (s_solo && !in_vehicle && foes_end() && ng_on() && (n_en || (s_fetch_on && now - s_fetch_on < 4000))) {      /* shields gone among Covenant that run out: back to where this life began (it was safe enough to save there), not behind the nearest box */
        static DWORD bk_t; static int bk; static V3 to;
        float sh = MEMF(mine + 0xF0), far_ = 0, nd = 99.0f, nl_ = 99.0f;
        {      /* the Mausoleum's bridge: its script only wants somebody at the entrance (x 405), so each life starts with a run for it, and on inside under the gallery: past x 421 it saves */
            static DWORD dl; static int odd; static DWORD run_t; static V3 run_at;
            if (s_life_t && dl != s_life_t && now - s_life_t < 4000 && sh > 0.9f && strstr(s_mem_map, "07a_") && me.x > 380.0f && me.x < 402.0f && fabsf(me.y + 172.0f) < 4.0f) {
                int a = ng_near(v3(411.0f, -172.0f, -7.9f), 3.0f, 2.0f);
                { int k, w = 0; for (k = 0; k < n_en; k++) if (dist2d(en[k].at, v3(402.0f, -172.0f, 0)) < 6.0f) w++; dl = s_life_t; odd = ++s_run_n % 3 == 0 && w < 4 && me.x > 391.0f; }      /* from farther back, after a while of fighting, he arrives in one piece */
                bot_log("[BOT] story: the entrance is %.0f away: %s\n", 405.0f - me.x, a < 0 ? "no floor known there" : odd ? "a run for it" : "a fight this time");
                if (a >= 0 && odd) { s_push_at = ng_v(a); s_push_t = run_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at); s_dash = 1; s_rush_t = now; }
            }
            static DWORD seen0; if (!seen0) seen0 = now;      /* no life begun yet after a load */
            int hn = n_en > 0; { int k; for (k = 0; k < n_en; k++) if (enemy_kind(en[k].obj) != EK_HUNTER) hn = 0; if (me.x < 361.0f) hn = 0; }      /* only the two Hunters left, and they came to this end: past them, the entrance is empty */
            int inway = 0; { int k; for (k = 0; k < 12; k++) if (s_foe_seen[k].t && now - s_foe_seen[k].t < 8000 && s_foe_seen[k].at.x > me.x && s_foe_seen[k].at.x < 398.0f) inway++; }
            if (!run_t && !(s_maus_in && now - s_maus_in < 600000) && (inway <= 2 || now - (s_life_t ? s_life_t : seen0) > 150000u) && now - (s_life_t ? s_life_t : seen0) > (s_life_t ? 22000u : 30000u) && sh > 0.95f && (hn || s_status_rounds >= 50 || now - (s_life_t ? s_life_t : seen0) > 150000u) && strstr(s_mem_map, "07a_") && me.x > (hn ? 361.0f : 377.5f) && me.x < 402.0f && fabsf(me.y + 172.0f) < 4.0f) {      /* close up and few of them about: 3 of 4 such runs got in, from farther back 2 of 9 */
                int a = ng_near(v3(411.0f, -172.0f, -7.9f), 3.0f, 2.0f);
                if (a >= 0) { bot_log("[BOT] story: the entrance is %.0f away: a run for it from here (%d in the way%s)\n", 405.0f - me.x, inway, hn ? ", Hunters only" : ""); s_push_at = ng_v(a); s_wait_t = 0; s_push_t = run_t = s_run_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at); s_dash = 1; s_rush_t = now; }
            }
            if (run_t && s_push_t && now - run_t < 40000 && me.x > 404.0f && s_push_at.x < 415.0f) {
                int a = ng_near(v3(424.0f, -182.0f, -9.3f), 2.0f, 1.0f);
                bot_log("[BOT] story: at the entrance, shields %.2f body %.2f: on, under the gallery%s\n", sh, MEMF(mine + 0xEC), a < 0 ? " (no floor known there)" : "");
                if (a >= 0) { s_push_at = ng_v(a); s_push_t = run_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at); }
            }
            if (!run_t && bridge_rods(me) && rod_dash(now) && sh > 0.12f) {      /* to the rod gun at once, before they come to meet him: no grenade, no step back */
                V3 wp; static DWORD said; float gd = dist2d(me, s_rod_at);
                if (now - said > 9000) { said = now; bot_log("[BOT] fight: a dash for the rod gun, %.1f away, shields %.2f\n", gd, sh); }
                s_run_t = now; bk = 0; bk_t = now; s_rush_on = now; s_rush_unit = NONE_IDX; s_unstick_until = 0; s_dash = 1; s_ng_own = s_rod_at; s_ng_own_t = now;
                if (gd > 0.7f) { if (gd > 2.0f && ng_next(me, s_rod_at, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; } else { move.x = s_rod_at.x - me.x; move.y = s_rod_at.y - me.y; } moving = 1; } else { move.x = move.y = 0; moving = 0; }
            }
            if (run_t && s_push_t && s_push_hard) run_at = s_push_at;
            else if (run_t && now - run_t < 26000 && me.x > 360.0f && !(s_life_t > run_t) && dist2d(me, run_at) > 2.0f) { s_push_at = run_at; s_push_t = now; s_push_hard = 1; s_push_d = dist3d(me, run_at); s_dash = 1; s_wait_t = 0; }      /* other rules (waiting, back to the save place) ended it after a step or two */
            if (run_t && s_push_t && s_push_hard && now - run_t < 26000 && me.x > 360.0f) { s_run_t = now; bk = 0; bk_t = now; s_rush_on = now; s_rush_unit = NONE_IDX; s_unstick_until = 0; { V3 wp; s_ng_own = s_push_at; s_ng_own_t = now; if (ng_next(me, s_push_at, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; } }
                if (me.x > (hn ? 371.0f : 384.0f) && me.x < 402.0f) {      /* the emptiest lane of the bridge's five: he ran into whoever stood in the middle of the ramp and was held there */
                    static int lane = -1; int ln, bl = -1; float bs = 1e9f;
                    for (ln = 0; ln < 6; ln++) {
                        float y = -174.3f + ln * 0.93f, c = 0.35f * fabsf(y - me.y) + (ln == lane ? -0.4f : 0.0f) + (me.x > 398.0f ? 0.5f * fabsf(y + 172.2f) : 0.0f); V3 q = { me.x + 2.0f, y, me.z };
                        if (ng_near(q, 0.7f, 1.2f) < 0) continue;
                        for (i = 0; i < n_en; i++) {
                            float ax = en[i].at.x - me.x, ay = fabsf(en[i].at.y - y);
                            if (ax < -0.3f || ax > 6.0f || fabsf(en[i].at.z - me.z) > 2.0f) continue;
                            if (ay < (hn ? 2.2f : 1.1f)) c += ((hn ? 2.2f : 1.1f) - ay) * (ax < 3.0f ? 4.0f : 2.0f);
                        }
                        if (c < bs) { bs = c; bl = ln; }
                    }
                    if (bl >= 0) { float y = -174.3f + bl * 0.93f; lane = bl; move.x = 1.6f; move.y = y - me.y; if (move.y > 1.6f) move.y = 1.6f; if (move.y < -1.6f) move.y = -1.6f; moving = 1; }
                }
            }
            else run_t = 0;
        }
        if (!bk) to = refuge(me);
        far_ = dist2d(me, to);
        for (i = 0; i < n_en; i++) { float a = dist2d(en[i].at, me), b = dist2d(en[i].at, to); if (a < nd) nd = a; if (b < nl_) nl_ = b; }
        if (!bk && sh < 0.4f && nd < 24.0f && far_ > (dist2d(to, s_life_at) > 0.1f ? 1.5f : 4.0f) && far_ < (strstr(s_mem_map, "07a_") && me.x > 366.0f && me.x < 400.0f ? 42.0f : 26.0f) && fabsf(to.z - me.z) < 5.0f && (nl_ > 5.0f || dist2d(to, s_life_at) > 0.1f) && now - bk_t > 1500) {
            bk = 1; bk_t = now; bot_log("[BOT] fight: shields %.2f: back to %.1f %.1f where it saved (%.0f away)\n", sh, to.x, to.y, far_);
        }
        if (bk && (s_hood_off || sh > 0.95f || now - bk_t > 18000 || s_life_t > bk_t || far_ > 44.0f)) { bk = 0; bk_t = now; }
        {      /* one at the foot of the ramp: cloaked, a punch, and back (a Jackal's shield stops shots from the front, not that) */
            static uint32_t vic; static DWORD t0, dbg; int v = -1; float bd = s_ndl ? 4.5f : 13.0f; int safe = dist2d(to, s_life_at) > 0.1f;
            {   /* a full needler lies behind them: that first, once a life */
                static DWORD ft, flife = 1; static int fst; static float psh = 1.0f; uint32_t f = NONE_IDX, fo = 0; int k, have = 0; V3 wp;
                if (!safe || me.z < 15.0f) fst = 2;
                else if (flife != s_life_t || sh - psh > 0.6f) { flife = s_life_t; fst = 0; ft = now; t0 = 0; bk = 0; bk_t = now - 5000; }      /* put back (a death soon after a save is not always seen as one) */
                psh = sh; s_ndl = have = 0;
                for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4); uint32_t op = o != NONE_IDX ? object_ptr(o) : 0; if (op && strstr(tag_name(MEM32(op)), "needler") && weapon_rounds(op) + (int16_t)MEM16(op + 0x22C) >= 15) have = 1; }
                s_ndl = have;
                if (fst == 0 && (now - ft > 45000 || !have)) { ft = now; fst = 1; }
                if (fst == 1) {
                    uint32_t size, hw, data, q; float fd = 60.0f;
                    if (pool(0x4ECBD0, &size, &hw, &data)) for (q = 0; q < hw; q++) {
                        uint32_t e = data + q * size, o;
                        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_weapon_type || !(o = MEM32(e + 8)) || MEM32(o + 0x14) != NONE_IDX || !strstr(tag_name(MEM32(o)), "needler") || weapon_rounds(o) + (int16_t)MEM16(o + 0x22C) < 40) continue;
                        if (v3_at(o + 0x64).y < -96.0f && dist3d(v3_at(o + 0x64), me) < fd) { fd = dist3d(v3_at(o + 0x64), me); f = ((uint32_t)MEM16(e) << 16) | q; fo = o; }
                    }
                    if (have || f == NONE_IDX || now - ft > 60000) { bot_log("[BOT] fight: the needler behind them: %s\n", have ? "got it" : f == NONE_IDX ? "none there" : "no way to it"); fst = 2; }
                    else {
                        V3 at = v3_at(fo + 0x64); int a = ng_near(at, 1.5f, 1.5f);
                        if (now - ft < 40) bot_log("[BOT] fight: a needler with %d rounds %.0f away first\n", weapon_rounds(fo) + (int16_t)MEM16(fo + 0x22C), fd);
                        t0 = 0; bk = 0; bk_t = now; s_fetch_on = s_rush_on = now; s_rush_unit = NONE_IDX;
                        if (fd < 3.5f) { if (s_pick_idx != f) { s_pick_idx = f; s_pick_t = now; s_pick_near = 0; s_pick_hold = 0; s_pick_same = 0; s_pick_ammo0 = 0; s_pick_want = 1; } }
                        if (a >= 0 && dist2d(me, ng_v(a)) > 0.8f) {
                            s_ng_own = ng_v(a); s_ng_own_t = now;
                            if (ng_next(me, s_ng_own, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; }
                        }
                    }
                }
            }
            if (t0 && (s_life_t > t0 || now - t0 > 9000)) t0 = 0;
            for (i = 0; i < n_en; i++) if (t0 && en[i].unit == vic && MEMF(en[i].obj + 0xEC) > 0.001f) v = i;
            if (t0 && (v < 0 || sh < (en[v].d > 4.0f ? 0.5f : 0.2f))) {
                bot_log("[BOT] fight: %s, %.0f away: back\n", v < 0 ? "that one is down (or gone)" : "too hot", far_);
                t0 = 0; if (far_ > 3.0f) { bk = 1; bk_t = now; }
            }
            if (safe && !t0 && !bk && !(s_rush_on == now && s_rush_unit == NONE_IDX) && sh > 0.9f && (now - s_camo_last > 15000 || now - s_camo_last < 800)) {
                for (i = 0; i < n_en; i++) {
                    int ek = enemy_kind(en[i].obj);
                    if ((ek != EK_JACKAL && ek != EK_GRUNT && ek != EK_SNIPER) || en[i].d > (ek == EK_JACKAL ? bd : 5.0f) || en[i].d > bd || fabsf(en[i].at.z - me.z) > 3.0f || MEMF(en[i].obj + 0xEC) <= 0.001f) continue;
                    bd = en[i].d; v = i;
                }
                if (v >= 0) { t0 = s_rush_t = now; vic = en[v].unit; bot_log("[BOT] fight: at the %s %.1f away with a punch\n", s_ek_names[enemy_kind(en[v].obj)], en[v].d); }
            }
            if (t0 && v >= 0) {
                V3 wp;
                s_rush_unit = vic; s_rush_on = now;
                if (en[v].d < 2.5f && en[v].los == 1) { move.x = en[v].at.x - me.x; move.y = en[v].at.y - me.y; moving = 1; s_unstick_until = 0; }
                else {
                    int a = ng_near(en[v].at, 1.5f, 1.5f); V3 g = a >= 0 ? ng_v(a) : en[v].at;
                    static V3 gg; if (dist2d(gg, en[v].at) > 1.5f) gg = g;
                    s_ng_own = gg; s_ng_own_t = now;
                    if (ng_next(me, gg, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
                }
            }
        }
        if (!(s_rush_on && now - s_rush_on < 100)) {      /* with such a place at hand: fights from its doorway, not out among them, until few are left */
            static int lash; static DWORD said; float far2 = far_; V3 to2 = to;
            if (s_refuge_ms < 300000) { to2 = v3(378.5f, -171.5f, -9.9f); far2 = me.x < 378.5f ? 0.0f : dist2d(me, to2); }      /* on the bridge the lower deck covers him from there: 20 s before all six at full shields */
            int out = !bk && n_en >= (s_refuge_ms < 300000 ? 3 : 2) && !s_all_dry && !(s_refuge_ms < 300000 && s_life_t && now - s_life_t < 20000 && sh > 0.45f && s_status_rounds > 5) && dist2d(to, s_life_at) > 0.1f && (!s_life_t || now - s_life_t < s_refuge_ms || (s_ndl && s_refuge_ms >= 300000));
            if (out && s_push_t) { s_push_t = 0; s_push_hard = 0; s_dash = 0; bot_log("[BOT] fight: no run through %d of them\n", n_en); }
            if (!out || far2 < 1.8f) lash = 0; else if (far2 > 3.6f) lash = 1;
            if (lash && s_pick_idx != NONE_IDX && s_pick_d0 < 7.0f && sh > 0.6f) {      /* a gun just outside: pulled back from it each time (the ledge, 2026-12-29: 3 min with a plasma pistol, 89 rounds 2.5 away) */
                static DWORD gun_said; lash = 0; if (now - gun_said > 8000) { gun_said = now; bot_log("[BOT] fight: a gun %.1f away: out of the doorway for it\n", s_pick_d0); }
            }
            if (lash) {
                V3 wp;
                if (now - said > 15000) { said = now; bot_log("[BOT] fight: %d of them: fighting from the doorway at %.1f %.1f (%.0f away)\n", n_en, to2.x, to2.y, far2); }
                s_ng_own = to2; s_ng_own_t = now;
                if (ng_next(me, to2, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
            }
        }
        if (bk && far_ > 1.2f) {
            V3 wp;
            s_ng_own = to; s_ng_own_t = now;
            if (ng_next(me, to, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
        }
    }
    { V3 ug, wp;
      if (s_solo && !in_vehicle && ng_on() && under_hold(me, now, &ug)) {
        s_ng_own = ug; s_ng_own_t = now;
        if (ng_next(me, ug, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
      } }
    if (s_solo && !in_vehicle && s_got_t && now - s_got_t < 12000 && s_life_t < s_got_t && foes_end() && ng_on() && dist2d(me, s_got_at) > 1.5f) {      /* a save place reached: back, so that it saves */
        V3 wp;
        if (ng_next(me, s_got_at, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
    }
    if (s_solo && !in_vehicle && !s_retreat && s_cur_wk >= 0) {
        V3 ov; int oi, left = 0;
        for (oi = 0; oi < 4; oi++) { uint32_t o = MEM32(mine + 0x218 + oi * 4), op = o != NONE_IDX ? object_ptr(o) : 0; if (op) left += weapon_rounds(op); }
        if (overlook(me, s_wk[s_cur_wk].band > 0 && s_wk[s_cur_wk].power >= 0.2f, target != NULL, n_en > 0, left, now, &ov)) {
            move.x = ov.x - me.x; move.y = ov.y - me.y; moving = dist2d(me, ov) > 0.5f; if (!moving) move.x = move.y = 0;
            s_unstick_until = 0; s_stuck_t = now; s_jump_until = 0;
        }
    }
    {   /* the bridge, empty now, for the rod gun or the needler that lies there: along its middle, another lane and a jump where a dead Hunter lies in the way */
        static DWORD lt; static V3 lp; static int ln; static const float lane[3] = { -172.2f, -173.3f, -171.1f };
        if (s_solo && !in_vehicle && s_maus_in && now - s_maus_in < 600000 && !n_en && now - s_rod_want < 500 && strstr(s_mem_map, "07a_") && me.x > 368.0f && me.x < 403.6f && fabsf(me.y + 172.0f) < 5.0f) {
            float gd = dist2d(me, s_rod_at); V3 g = s_rod_at;
            if (gd > 2.2f) { g.x = me.x + (s_rod_at.x > me.x ? 2.0f : -2.0f); g.y = lane[ln]; if (fabsf(me.y - lane[ln]) > 1.0f) g.x = me.x; }
            move.x = g.x - me.x; move.y = g.y - me.y; moving = gd > 0.5f; if (!moving) move.x = move.y = 0;
            s_unstick_until = 0; s_got_t = 0; s_stuck_t = now; s_ng_own = s_rod_at; s_ng_own_t = now;
            if (now - lt > 1000) { if (moving && now - lt < 3000 && dist2d(lp, me) < 0.5f) { s_jump_until = now + 200; ln = (ln + 1) % 3; } lp = me; lt = now; }
            goto errand_done;
        }
    }
    if (s_solo && !in_vehicle && s_maus_in && now - s_maus_in < 600000 && !n_en && strstr(s_mem_map, "07a_") && me.x > 368.0f && me.x < 403.6f && fabsf(me.y + 172.0f) < 5.0f && ((s_pick_idx == NONE_IDX && now - s_grab_t > 1500) || (me.x > 399.0f && fabsf(me.y + 172.2f) > 2.2f))) {      /* out on the bridge for a gun: straight back in (a step he was once held up at is shut on the floor map for minutes, and he looked for another way) */
        static V3 lp; static DWORD lt; V3 g = { fabsf(me.y + 172.2f) > 1.0f ? me.x + (me.x < 399.0f ? 0.2f : 2.0f) : 407.0f, -172.2f, me.z };      /* to the middle first: along the rail the ramp's edge stops him (2026-12-29, a minute) */
        move.x = g.x - me.x; move.y = g.y - me.y; moving = 1; s_unstick_until = 0; s_got_t = 0; s_stuck_t = now;
        if (now - lt > 1200) { if (dist2d(lp, me) < 0.6f) s_jump_until = now + 200; lp = me; lt = now; }
    }
errand_done: ;
    if (s_solo && !in_vehicle && strstr(s_mem_map, "07a_") && me.x > 403.5f && me.x < 434.0f && me.y > (me.x < 420.0f || now - s_blade_go < 3000 || (s_maus_in && now - s_maus_in < 600000) ? -184.0f : -177.0f) && me.y < -167.0f && !(s_run_t && now - s_run_t < 1000) && ng_on()) {      /* the Mausoleum's entrance (it saves there): the corner just inside, till the two sides in the room have thinned each other out */
        static DWORD ct, said; static int left = 9, in; V3 h = { 406.8f, -174.9f, -7.9f }; float d = dist2d(me, h);      /* the side passage off the entrance: neither the bridge nor the room sees into it */
        if (now - ct > 1000) {
            uint32_t size, hw, data, q; ct = now;
            if (pool(0x4ECBD0, &size, &hw, &data)) for (left = 0, q = 0; q < hw; q++) {
                uint32_t e = data + q * size, o; V3 at;
                if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || o == mine || MEMF(o + 0xEC) <= 0.001f || enemy_kind(o) == EK_OTHER) continue;
                at = v3_at(o + 0x64); if (at.x > 400.0f && at.x < 446.0f && fabsf(at.y + 172.0f) < 16.0f && at.z < 0.0f) left++;
            }
        }
        {   /* few left, all on their gallery: a better gun first, then at them with full shields and back behind the corner when those go */
            static int hunt; static DWORD life = 1, t0, hs; if (now - hs > 5000) { int q2; hs = now; for (q2 = 0; q2 < n_en; q2++) if (enemy_kind(en[q2].obj) == EK_HUNTER && en[q2].d < 25.0f && en[q2].at.x > 404.0f) break; s_maus_hn = q2 < n_en && left <= 2; } float sh = MEMF(mine + 0xF0); int many;
            static V3 was; if (life != s_life_t || dist3d(was, me) > 5.0f) { life = s_life_t; t0 = now; hunt = 0; }
            was = me; s_maus_t0 = t0;
            many = now - t0 > 50000 ? 99 : 4;      /* the ones from the bridge are gone by then and the two sides have done what they will: raids from the passage, back to it when the shields go */ V3 spot = { 417.3f, -173.5f, -8.4f };
            if (left <= 3 && !s_maus_rod) spot = v3(417.0f, -178.0f, -7.34f);      /* on their gallery, near enough for the needles */
            s_maus_in = now; s_maus_left = left;
            s_maus_hunt = 0;
            if (left > many || sh < (now - s_blade_go < 1000 ? 0.02f : me.y < -176.6f && me.z > -8.3f ? 0.35f : 0.55f)) { if (hunt) bot_log("[BOT] entrance: back behind the corner, shields %.2f, %d left\n", sh, left); hunt = 0; }
            else if (!hunt && sh > 0.95f && !s_all_dry) { hunt = 1; bot_log("[BOT] entrance: %d left: at them\n", left); }
            if (kind_has(mine, "flak_cannon") && kind_has(mine, "needler")) s_pick_idx = NONE_IDX;
            if (LOOTING) {      /* the loaded gun first */
                V3 wp; s_hole_t = s_cross_t = now; s_unstick_until = 0; s_ng_own = s_loot_at; s_ng_own_t = now; s_got_t = 0;
                if (dist2d(me, s_loot_at) > 0.6f || fabsf(me.z - s_loot_at.z) > 1.2f) { if (dist2d(me, s_loot_at) < 1.5f || ng_next(me, s_loot_at, now, &wp) != 1) wp = s_loot_at; move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; } else { move.x = move.y = 0; moving = 0; }
                goto corner_done;
            }
            if (left > 2 && !hunt && s_pick_idx != NONE_IDX && (s_all_dry || (sh > 0.9f && left <= many))) goto corner_done;
            if (hunt && left > 0) {
                s_maus_hunt = now; s_got_t = 0;
                if (me.y < -176.6f && me.z > -8.3f && !s_all_dry) s_pick_idx = NONE_IDX;
                if (s_pick_idx != NONE_IDX && object_ptr(s_pick_idx) && (s_all_dry || (sh > 0.6f && (!target || target->d > 5.0f)))) {
                    V3 pa = v3_at(object_ptr(s_pick_idx) + 0x64), wp;
                    if (pa.x < 420.0f || left <= 2) {
                        if (dist2d(me, pa) > 1.0f && ng_next(me, pa, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; s_ng_own = pa; s_ng_own_t = now; }
                        goto corner_done;
                    }
                }
                if (left <= 3 && sword_has(mine) && s_pick_idx == NONE_IDX) {      /* a sword from the floor: one lunge each */
                    uint32_t size, hw, data, q; float b = 99.0f; V3 tq, wp; static DWORD bs;
                    if (pool(0x4ECBD0, &size, &hw, &data)) for (q = 0; q < hw; q++) {
                        uint32_t e = data + q * size, o; V3 at;
                        if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || o == mine || MEMF(o + 0xEC) <= 0.001f || enemy_kind(o) == EK_OTHER || enemy_kind(o) == EK_HUNTER) continue;
                        at = v3_at(o + 0x64); if (at.x < 404.0f || at.x > 446.0f || fabsf(at.y + 172.0f) > 16.0f || at.z > 0.0f) continue;
                        if (dist3d(at, me) < b) { b = dist3d(at, me); tq = at; }
                    }
                    if (b < 40.0f) {
                        if (!s_blade_go || now - s_blade_go > 3000) bot_log("[BOT] entrance: at them with the sword, the nearest %.1f away\n", b);
                        s_blade_go = bs = now; s_ng_own = tq; s_ng_own_t = now;
                        if (tq.z > -8.6f && me.y > -177.4f && me.x < 420.0f) {      /* along the wall on to their gallery, not down the ramp and under it */
                            static DWORD jt; V3 g = { 417.0f, -178.0f, -7.3f }, a = { 415.1f, -175.9f, -7.6f };
                            wp = g; if (me.y > -175.4f && dist2d(me, a) > 0.45f) { s_ng_own = a; if (ng_next(me, a, now, &wp) != 1) wp = me.x < 408.6f && me.y < -173.4f ? v3(408.0f, -172.6f, me.z) : a; }
                            if (me.x > 414.9f && me.y < -174.8f && now - jt > 900) { jt = now; s_jump_until = now + 150; }
                        } else if (b < 3.0f || ng_next(me, tq, now, &wp) != 1) wp = tq;
                        move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1;
                        goto corner_done;
                    }
                }
                if (left == 1 && target && target->los == 1) ;      /* the last one: after it */
                else if (s_maus_hn) { if (target && target->d < 8.0f && enemy_kind(target->obj) == EK_HUNTER) { V3 b = { me.x > 412.0f ? 407.5f : 402.0f, -172.3f, -7.9f }, wp; if (ng_next(me, b, now, &wp) == 1) { move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; s_ng_own = b; s_ng_own_t = now; } } }      /* the two Hunters alone: shooting on the way back from them, out over the bridge if need be */
                else if (spot.y < -177.0f && me.y < -176.6f && me.z > -8.3f) {      /* on their gallery: on along it till one is in sight, then at it with the needles from where he stands */
                    static DWORD jt; static V3 jp; V3 wp = me.y > -179.2f ? v3(417.7f, -179.7f, -7.3f) : v3(418.4f, -181.7f, -7.3f);      /* the gallery has a hole at x 417-420: round it by the back wall, from where all of them stand in one line */
                    {   /* nothing in sight from there for 10 s and rounds in the gun: to the front edge, down at them from above, till the shields go (they stood below it for minutes, 2026-12-29) */
                        static DWORD on, seen; static int front; uint32_t wi, cw = current_weapon(mine, &wi); int rn = cw ? weapon_rounds(cw) + (int16_t)MEM16(cw + 0x22C) : 0;
                        if (now - on > 1500) { front = 0; seen = now; }
                        on = now; if (target && target->los == 1) seen = now;
                        if (!front && now - seen > 10000 && rn >= 2 && !s_all_dry && sh > 0.95f) { front = 1; bot_log("[BOT] entrance: %d left and none in sight: to the gallery's front edge, %d rounds\n", left, rn); }
                        if (front) wp = v3(418.7f, -178.2f, -7.3f);
                    }
                    if (target && target->los == 1 && target->d < 3.2f) wp = v3(417.2f, -178.4f, -7.3f);
                    if (dist2d(me, wp) > 0.45f) {
                        move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; s_stuck_t = now; s_ng_own = wp; s_ng_own_t = now;
                        if (now - jt > 700) { if (dist2d(jp, me) < 0.25f) s_jump_until = now + 150; jp = me; jt = now; }
                    } else { moving = 0; move.x = move.y = 0; s_jump_until = 0; s_stuck_t = now; }
                    if (me.x > 419.9f && move.x > 0.0f) { move.x = me.x > 420.4f ? -1.0f : 0.0f; if (fabsf(move.y) < 0.1f) moving = me.x > 420.4f; }      /* past 420.9 two more Hunters and four Brutes are placed */
                }
                else if (spot.y < -177.0f && dist2d(me, spot) > 0.8f && me.z > -8.3f) {      /* between the wall and the crates: to where the gap starts, then slantwise through it */
                    static DWORD jt; static V3 jp; V3 a = { 415.1f, -175.9f, -7.6f }, wp = spot;
                    if (me.y > -175.4f && dist2d(me, a) > 0.45f) { s_ng_own = a; s_ng_own_t = now; if (ng_next(me, a, now, &wp) != 1) wp = me.x < 408.6f && me.y < -173.4f ? v3(408.0f, -172.6f, me.z) : a; }
                    move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; s_stuck_t = now; s_ng_own_t = now;
                    if (now - jt > 700) { if (dist2d(jp, me) < 0.25f) s_jump_until = now + 150; jp = me; jt = now; }
                }
                else if (dist2d(me, spot) > 1.8f) { V3 wp; if (ng_next(me, spot, now, &wp) != 1) wp = spot; s_ng_own = spot; s_ng_own_t = now; move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_unstick_until = 0; }
                else if (me.x > 419.0f && move.x > 0.0f) move.x = -move.x;      /* not into the middle: two more Hunters come */
                goto corner_done;
            }
        }
        if (left > 2 || (left > 0 && !s_maus_hn && MEMF(mine + 0xF0) < 0.95f)) {
            static DWORD hj; if (now > hj) hj = 0;
            if (now - said > 15000) { said = now; bot_log("[BOT] entrance: holding its corner, %.1f away, %d of them left in the room, shields %.2f\n", d, left, MEMF(mine + 0xF0)); }
            if (d < 0.4f) in = 1; else if (d > 0.9f) in = 0;
            if (s_all_dry && target && target->los == 1 && target->d < 4.0f && fabsf(target->at.z - me.z) < 0.9f && MEMF(mine + 0xF0) > 0.55f && enemy_kind(target->obj) != EK_HUNTER && !holds_sword(target->obj)) {      /* empty hands and one of them right there: at it with the fist, not looking at it (two minutes, 2026-12-29) */
                static DWORD said2; if (now - said2 > 5000) { said2 = now; bot_log("[BOT] entrance: empty hands: at the one %.1f away with the fist\n", target->d); }
                move.x = target->at.x - me.x; move.y = target->at.y - me.y; moving = 1; in = 0; s_hole_t = now;
            }
            else if (me.y < -178.3f && me.z > -8.3f && me.x < 421.4f) { static V3 hp; static DWORD ht; V3 g = { 420.4f, -180.2f, -9.3f }; in = 0; s_hole_t = now; s_cross_t = now; if (now - ht > 900) { if (now - ht < 2500 && dist2d(hp, me) < 0.25f) hj = now + 150; hp = me; ht = now; } move.x = g.x - me.x; move.y = g.y - me.y; moving = 1; s_ng_own = h; s_ng_own_t = now; }      /* off the gallery by its hole into the tunnel: out of their sight at once */
            else if (target && target->d < 7.0f && (target->los == 1 || target->d < 3.6f) && target->at.x < 413.0f && enemy_kind(target->obj) == EK_HUNTER) {      /* the bridge's Hunters came after him: up to them and round them. Standing 4.8 before one he took its cannon till dead, 8 of 10 (2026-12-29) */
                V3 hd; if (!hunter_dance(me, mine, target, en, n_en, now, &hd)) { float hx = target->at.x - me.x, hy = target->at.y - me.y, z = now % 1600 < 800 ? 0.7f : -0.7f; hd.x = hx - hy * z; hd.y = hy + hx * z; } move.x = hd.x; move.y = hd.y; moving = 1; s_unstick_until = 0; s_stuck_t = now;
            }
            else if (in) { moving = 0; move.x = move.y = 0; }
            else { V3 wp; if (ng_next(me, h, now, &wp) != 1) wp = h; move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_ng_own = h; s_ng_own_t = now; }
            s_unstick_until = 0; s_stuck_t = now; s_jump_until = hj; s_got_t = 0;
        }
corner_done: ;
    }
    if (s_solo && !in_vehicle && s_mem_map[0] == '0' && strstr(s_mem_map, "07a_") && me.x > 412.0f && me.x < 434.0f && me.y < -175.5f && me.z < -8.4f && ng_on() && !(s_maus_in && now - s_maus_in < 600000)) {      /* the Mausoleum's tunnel: the end of it and nowhere else, for as long as any of them are about (three lives of a minute and more there, each lost just outside it) */
        static DWORD foe_t, said; static int in; V3 h = { 424.0f, -181.8f, -9.3f }; float d = dist2d(me, h);
        if (n_en) foe_t = now;
        if (foe_t && now - foe_t < 12000 && !(s_all_dry && s_pick_idx != NONE_IDX)) {
            if (d < 0.45f) in = 1; else if (d > 0.9f) in = 0;
            if (now - said > 20000) { said = now; bot_log("[BOT] tunnel: holding it, %.1f from its end, %d in view, shields %.2f\n", d, s_crowd, MEMF(mine + 0xF0)); }
            if (in) { moving = 0; move.x = move.y = 0; }
            else {
                V3 wp; int r = fabsf(me.x - 424.0f) < 0.6f && me.y < -178.5f ? 0 : ng_next(me, h, now, &wp);
                if (r != 1) wp = h;
                move.x = wp.x - me.x; move.y = wp.y - me.y; moving = 1; s_ng_own = h; s_ng_own_t = now;
            }
            s_unstick_until = 0; s_stuck_t = now; s_jump_until = 0; s_got_t = 0;
        }
    }
    if (s_walk_out && s_push_t && !in_vehicle && now - s_cross_t > 400) {      /* the last yard is won: along the line, not off the ledge's edge; past the last wave without a stop */
        V3 rl, ld; float st = 0;
        if (!ng_air(me, vel_at(mine), now, &ld) && yard_rail(me, &rl, &st)) {
            move.x = (rl.x - me.x) * 2.0f; move.y = (rl.y - me.y) * 2.0f; moving = 1; s_unstick_until = 0;
            if (yard_wave(me) && (me.y > 14.5f || !target || target->d > 9.0f)) { if (me.y > 14.5f) s_run_t = now; want_yaw = atan2f(move.y, move.x); want_pitch = 0; facing_set = 1; }
            else if (!target || target->d > 12.0f) { want_yaw = atan2f(move.y, move.x); want_pitch = 0; facing_set = 1; }
            s_wave_rail = now;
            if (yard_wave(me) && me.y < 17.0f) {      /* a Ghost comes up the narrow way out and runs him over (2026-12-27, 3 times at 190.6 9): aboard it as it comes */
                static DWORD said, try_t; int gi; uint32_t gv = NONE_IDX, go = 0; float gd = 9.0f;
                for (gi = 0; gi < n_en; gi++) {
                    uint32_t v = MEM32(en[gi].obj + 0x14), vo; float d;
                    if (v == NONE_IDX || !(vo = object_ptr(v)) || !strstr(tag_name(MEM32(vo)), "ghost")) continue;
                    d = dist3d(v3_at(vo + 0x64), me); if (d < gd) { gd = d; gv = v; go = vo; }
                }
                if (gv != NONE_IDX) {
                    V3 gp = v3_at(go + 0x64), v = vel_at(go); float cl = ((me.x - gp.x) * v.x + (me.y - gp.y) * v.y) / (gd > 0.1f ? gd : 0.1f);
                    if (gd < 3.6f && now - try_t > 1800) { try_t = now; s_board_until = now + 1500; bot_log("[BOT] hijack: holding X as it comes (%.1f away)\n", gd); }
                    if (gd < 3.4f && cl > 0.03f) s_jump_until = now + 150;
                    if (now < s_board_until) hold_x = 1;
                    want_yaw = atan2f(gp.y - me.y, gp.x - me.x); want_pitch = 0; facing_set = 1;
                }
            }
            if (me.x > 216.5f && me.y > 23.0f && me.y < 28.0f) {      /* the quiet corner: three Brutes step out farther on; with an Elite along they have two to shoot at (2026-12-27: alone 0 of 9) */
                static DWORD life, t0; static int went;
                if (life != s_life_t) { life = s_life_t; t0 = now; went = 0; bot_log("[BOT] story: waiting for an Elite to come along\n"); }
                if (!went && (now - t0 > 3000 || yard_friend())) { went = 1; bot_log("[BOT] story: %s after %.0f s: on\n", now - t0 > 3000 ? "nobody came" : "an Elite is along", (now - t0) / 1000.0f); }
                if (!went) { V3 w = { 219.0f, 26.0f, 13.3f }; s_push_t = now; s_stuck_t = now; move.x = w.x - me.x; move.y = w.y - me.y; moving = dist2d(me, w) > 0.6f; s_jump_until = 0; }
            }
        }
    }
    /* the control room's front (2026-12-27): the door waits for two Wraiths, and a plasma rifle does nothing to them: cloak on,
     * straight at the nearest and up on it */
    if (s_solo && !in_vehicle && s_mode == BOT_LEAD && strstr(s_mem_map, "08b_") && s_hijack_idx == NONE_IDX && s_drive_idx == NONE_IDX && s_hood_idx == NONE_IDX && !s_hood_off) {
        static uint32_t who; static DWORD t0, off, st; static V3 sp; int v = -1; float sh = MEMF(mine + 0xF0);
        for (i = 0; i < n_en; i++) {
            uint32_t hv = MEM32(en[i].obj + 0x14);
            if (hv == NONE_IDX || !object_ptr(hv) || !strstr(tag_name(MEM32(object_ptr(hv))), "wraith") || fabsf(en[i].at.z - me.z) > 6.0f) continue;
            if (en[i].d < (who == hv ? 34.0f : 26.0f) && (v < 0 || en[i].d < en[v].d)) v = i;
        }
        if (v < 0) who = 0;
        else {
            uint32_t hv = MEM32(en[v].obj + 0x14); V3 w = v3_at(object_ptr(hv) + 0x64);
            if (who != hv) { if (sh > 0.7f && now - off > 2500) { who = hv; t0 = st = now; sp = me; bot_log("[BOT] fight: at the Wraith %.0f away, to get on top\n", en[v].d); } }
            else if ((sh < 0.2f && en[v].d > 9.0f) || now - t0 > 15000) { who = 0; off = now; bot_log("[BOT] fight: not to that Wraith (%.0f away, shields %.2f)\n", en[v].d, sh); }
            if (who == hv) {
                s_rush_t = now; move.x = w.x - me.x; move.y = w.y - me.y; moving = 1; s_unstick_until = 0; s_stuck_t = now; s_cross_t = now;
                if (dist2d(sp, me) > 0.6f) { sp = me; st = now; } else if (now - st > 700) { st = now; s_jump_until = now + 150; }
                if (en[v].d < 8.5f) { s_hijack_idx = hv; s_hijack_t = now; s_hijack_tries = 0; s_hijack_try_t = 0; who = 0; bot_log("[BOT] hijack: the Wraith, %.1f away\n", en[v].d); }
            }
        }
    }
    if (s_solo && !in_vehicle && s_mode == BOT_LEAD && strstr(s_mem_map, "08b_") && s_hijack_idx != NONE_IDX && object_ptr(s_hijack_idx) && strstr(tag_name(MEM32(object_ptr(s_hijack_idx))), "wraith")) {
        /* beside it now: no fighting steps, right up against the hull (2 wide, not 1.3), X held, up on it with a jump when it blocks */
        V3 w = v3_at(object_ptr(s_hijack_idx) + 0x64); static V3 sp; static DWORD st, said; float d2 = dist2d(me, w);
        move.x = w.x - me.x; move.y = w.y - me.y; moving = 1; s_unstick_until = 0; s_stuck_t = now; s_cross_t = now; s_rush_t = now;
        want_yaw = atan2f(move.y, move.x); want_pitch = -0.1f; facing_set = 1; target = NULL;
        if (d2 < 3.6f && now % 1700 < 1300) hold_x = 1;
        if (dist2d(sp, me) > 0.6f) { sp = me; st = now; } else if (now - st > 900) { st = now; s_jump_until = now + 150; }
    }
    if (s_solo && !in_vehicle && now - s_wr_t < 100) {      /* the empty Wraith's seat before anything else: safe in there, dead beside it */
        move.x = s_wr_to.x - me.x; move.y = s_wr_to.y - me.y; moving = dist2d(me, s_wr_to) > 0.08f; s_unstick_until = 0; s_stuck_t = now; s_cross_t = now; target = NULL;
        if (now < s_board_until) hold_x = 1;
    }
    { V3 rt; static V3 rp; static DWORD rpt; int rk;
      static int jb_good; static DWORD jb_y, jb_life;
      if (s_solo && !in_vehicle && strstr(s_mem_map, "08b_")) {
        uint32_t jw, jx, jo; int g1, g2; jw = current_weapon(mine, &jx); jo = 0; { int q; for (q = 0; q < 4 && !jo; q++) { uint32_t o = MEM32(mine + 0x218 + q * 4); if (o != NONE_IDX && o != jx) jo = object_ptr(o); } }
#define JB_GOOD(w) ((w) && (sword_in(w) || ((strstr(tag_name(MEM32(w)), "carbine") || strstr(tag_name(MEM32(w)), "beam_rifle")) && weapon_rounds(w) >= 6)))
        g1 = JB_GOOD(jw); g2 = JB_GOOD(jo); jb_good = g1;
        if (jb_life != s_life_t) { jb_life = s_life_t; s_jb_arm = 0; }
        if (g1 && g2) s_jb_arm = 1;
      }
      if (s_solo && !in_vehicle && s_mode == BOT_LEAD && (rk = fore_run(me, now, &rt)) != 0) {
        move.x = (rt.x - me.x) * 2.0f; move.y = (rt.y - me.y) * 2.0f; moving = rk == 1 || dist2d(me, rt) > 0.4f; if (!moving) { move.x = move.y = 0; rp = me; rpt = now; s_jump_until = 0; } s_unstick_until = 0; s_stuck_t = now; s_cross_t = now; s_probe_off_until = now + 300;
        if (dist2d(rp, me) > 0.5f) { rp = me; rpt = now; } else if (now - rpt > 700) { rpt = now; s_jump_until = now + 150; }
        if (moving && (!target || target->d > 7.0f || target->los != 1)) { want_yaw = atan2f(move.y, move.x); want_pitch = 0; facing_set = 1; }
        if (now - s_cut_shoot < 250) { target = NULL; want_yaw = atan2f(s_cut_at.y - me.y, s_cut_at.x - me.x); want_pitch = atan2f(s_cut_at.z - eye.z, dist2d(s_cut_at, me)); facing_set = 1; }
        if (now - s_jb_x < 100) { s_jump_until = 0; rpt = now; if (jb_good) { if (now - jb_y > 1600) jb_y = s_switch_t = now; } else if (now - jb_y > 700) hold_x = 1; }      /* the blade on the platform */
      } }
    if (s_solo && !in_vehicle && now - s_plat_t < 500) {
        move.x = (s_plat_to.x - me.x) * 2.0f; move.y = (s_plat_to.y - me.y) * 2.0f; moving = dist2d(me, s_plat_to) > 0.2f; s_unstick_until = 0; s_jump_until = 0; s_stuck_t = now;
    }
    if (s_solo && moving && !in_vehicle && !ng_trap(s_mem_map, me)) {
        float l = sqrtf(move.x * move.x + move.y * move.y);
        if (l > 0.001f && ng_trap(s_mem_map, v3(me.x + move.x / l, me.y + move.y / l, me.z))) {
            if (!ng_trap(s_mem_map, v3(me.x + move.x / l, me.y, me.z)) && fabsf(move.x) > 0.3f * l) move.y = 0;
            else if (!ng_trap(s_mem_map, v3(me.x, me.y + move.y / l, me.z)) && fabsf(move.y) > 0.3f * l) move.x = 0;
            else moving = 0;
        }
    }
    if (s_solo && !in_vehicle && key_hold(me, now, mine, en, n_en, &move, &moving)) ;      /* after whatever a fight wanted */
    if (moving && !in_vehicle) {
        float len = sqrtf(move.x * move.x + move.y * move.y), fx = cosf(yaw), fy = sinf(yaw), mx, my, k = moving == 2 ? 0.8f : 1.4f;
        if (len > 0.001f) { move.x /= len; move.y /= len; }
        mx = move.x * fy - move.y * fx;                 /* right */
        my = move.x * fx + move.y * fy;                 /* forward */
        if (now < s_unstick_until) { mx = s_unstick_dir; my = s_unstick_fwd; }
        if (s_solo && now - s_rim_t < 500 && !s_vt_t) {      /* no step past the floor of a narrow place, no hop */
            float wx = my * fx + mx * fy, wy = my * fy - mx * fx, wl = sqrtf(wx * wx + wy * wy);
            s_jump_until = 0;
            if (wl > 0.05f && ng_near(v3(me.x + wx / wl * 0.7f, me.y + wy / wl * 0.7f, me.z), 0.36f, 0.7f) < 0) {
                float ax = 0, ay = 0;
                if (fabsf(wx) > 0.2f * wl && ng_near(v3(me.x + (wx > 0 ? 0.7f : -0.7f), me.y, me.z), 0.36f, 0.7f) >= 0) ax = wx;
                else if (fabsf(wy) > 0.2f * wl && ng_near(v3(me.x, me.y + (wy > 0 ? 0.7f : -0.7f), me.z), 0.36f, 0.7f) >= 0) ay = wy;
                mx = ax * fy - ay * fx; my = ax * fx + ay * fy;
            }
        }
        if (s_solo && target && ng_on() && now - s_cross_t > 400 && !(s_hole_t && now - s_hole_t < 300) && !s_vt_t && ng_near(me, 0.6f, 0.7f) >= 0) {      /* in a fight: no side-step over the rim of a pit, whatever the look down says */
            float wx = my * fx + mx * fy, wy = my * fy - mx * fx, wl = sqrtf(wx * wx + wy * wy);
#define PIT(dx, dy) (ng_near(v3(me.x + (dx) * 0.8f, me.y + (dy) * 0.8f, me.z - 1.0f), 0.45f, 2.9f) < 0 && ng_near(v3(me.x + (dx) * 1.5f, me.y + (dy) * 1.5f, me.z - 1.0f), 0.45f, 2.9f) < 0)
            int on_way = 0, ri;      /* along its own route on a run: that is floor (2026-12-26: stood 5 s at the foot of a ramp) */
            if (s_push_t && s_dash) for (ri = s_ngr_pos; ri < s_ngr_n && ri < s_ngr_pos + 5; ri++) {
                V3 rp = ng_v(s_ngr[ri]); float rx = rp.x - me.x, ry = rp.y - me.y, rl = sqrtf(rx * rx + ry * ry);
                if (rl > 0.3f && rl < 3.0f && fabsf(rp.z - me.z) < 1.6f && (rx * wx + ry * wy) > 0.8f * rl * wl) { on_way = 1; break; }
            }
            if (wl > 0.05f && !on_way && PIT(wx / wl, wy / wl)) {
                float ax = 0, ay = 0; static DWORD said;
                if (fabsf(wx) > 0.2f * wl && !PIT(wx > 0 ? 1.0f : -1.0f, 0.0f)) ax = wx;
                else if (fabsf(wy) > 0.2f * wl && !PIT(0.0f, wy > 0 ? 1.0f : -1.0f)) ay = wy;
                mx = ax * fy - ay * fx; my = ax * fx + ay * fy; s_jump_until = 0;
                if (now - said > 10000) { said = now; bot_log("[BOT] fight: the rim of a pit at %.1f %.1f %.1f: not over it\n", me.x, me.y, me.z); }
            }
            {   /* and off the very edge: along it, it slid over a little at a time (Sacred Icon's bridge, 4 times) */
                static const float d8[8][2] = { { 1, 0 }, { 0.707f, 0.707f }, { 0, 1 }, { -0.707f, 0.707f }, { -1, 0 }, { -0.707f, -0.707f }, { 0, -1 }, { 0.707f, -0.707f } };
                float ax = 0, ay = 0, al; int e;
                for (e = 0; e < 8; e++)
                    if (PIT(d8[e][0], d8[e][1]) && ng_near(v3(me.x + d8[e][0] * 0.55f, me.y + d8[e][1] * 0.55f, me.z - 1.5f), 0.36f, 2.4f) < 0) { ax -= d8[e][0]; ay -= d8[e][1]; }
                al = sqrtf(ax * ax + ay * ay);
                if (al > 0.5f) {
                    ax = my * fx + mx * fy + ax / al * 0.8f; ay = my * fy - mx * fx + ay / al * 0.8f; al = sqrtf(ax * ax + ay * ay);
                    if (al > 1.0f) { ax /= al; ay /= al; }
                    mx = ax * fy - ay * fx; my = ax * fx + ay * fy; s_jump_until = 0;
                }
            }
#undef PIT
        }
        if (s_solo && ng_on() && !s_vt_t && (now - s_plug_t < 500 || (target && now - s_cross_t > 400 && now - s_key_t > 1000 && now >= s_unstick_until && ng_near(me, 0.6f, 0.7f) < 0))) {
            /* in a fight on something no floor map knows (Sacred Icon's plugs, a car): rays tell where it ends, and not past that (2026-12-29: twice off a plug into its shaft) */
            static DWORD look, ok_t, said;
            float wx = my * fx + mx * fy, wy = my * fy - mx * fx; int q, k, have = 0;
            if (now - look > 120) { look = now; s_kr_me = me; if (gt_run(key_rays)) ok_t = now; }
            for (k = 0; k < 16; k++) have += s_kr_r[k] > 0;
            if (now - ok_t < 400 && have >= 3 && wx * wx + wy * wy > 0.0025f) {
                float want = atan2f(wy, wx), wl = sqrtf(wx * wx + wy * wy);
                q = (int)floorf(want / 0.3926991f + 0.5f) & 15;
                if (s_kr_r[q] < 1.0f) {
                    for (k = 1; k < 7; k++) { int t = (q + ((k & 1) ? (k + 1) / 2 : -k / 2)) & 15; if (s_kr_r[t] > 1.0f) { q = t; break; } }
                    if (k < 7) { wx = cosf(q * 0.3926991f) * wl; wy = sinf(q * 0.3926991f) * wl; } else wx = wy = 0;
                    mx = wx * fy - wy * fx; my = wx * fx + wy * fy; s_jump_until = 0;
                    if (now - said > 10000) { said = now; bot_log("[BOT] fight: the end of what it stands on at %.1f %.1f %.1f: not past it\n", me.x, me.y, me.z); }
                }
            }
        }
        /* Oracle's cable room: walkways round a pit on both sides, holes too narrow for the look above (it lets a step pass with floor at
         * 1.5), and with no target nothing looked at all: 9 of 12 deaths were falls at good health (2026-12-28). Every step on foot needs
         * floor at 0.55 and at 1.0, else the nearest way round that has it */
        if (s_solo && ng_on() && s_ng_rim && g_h2_ng_bsp == 2 && strstr(s_mem_map, "04b_floodlab") && !s_vt_t && ng_near(me, 0.6f, 0.7f) >= 0) {
            float wx = my * fx + mx * fy, wy = my * fy - mx * fx, wl = sqrtf(wx * wx + wy * wy);
#define FLR(cx, cy) (ng_near(v3(me.x + (cx) * 0.55f, me.y + (cy) * 0.55f, me.z - 0.4f), 0.38f, 1.5f) >= 0 && ng_near(v3(me.x + (cx), me.y + (cy), me.z - 0.4f), 0.4f, 1.6f) >= 0)
            if (wl > 0.05f && !FLR(wx / wl, wy / wl)) {
                static DWORD bent; float a0 = atan2f(wy, wx), a1 = 0; int t, ok = 0;
                for (t = 1; t <= 10 && !ok; t++) { a1 = a0 + ((t & 1) ? 0.4f : -0.4f) * ((t + 1) / 2); ok = FLR(cosf(a1), sinf(a1)); }
                wx = ok ? cosf(a1) * wl : 0; wy = ok ? sinf(a1) * wl : 0;
                mx = wx * fy - wy * fx; my = wx * fx + wy * fy; s_jump_until = 0;
                if (now - bent > 5000) bot_log("[BOT] walkway: no floor ahead at %.1f %.1f %.1f: %s\n", me.x, me.y, me.z, ok ? "round it" : "standing");
                bent = now;
            }
#undef FLR
        }
        /* multiplayer: the same look before every step beside a pit, in a fight above all. The ray's answer below is a tick old and stops
         * the bot when it already slides off the lip: 7 of 7 falls on Ascension at three platform edges (2026-12-29). A drop of up to
         * 3.6 is still a way down */
        if (s_mp && ng_on() && !s_vt_t && !(s_route_used && now - s_ng_follow_t < 300) && ng_near(me, 0.7f, 0.7f) >= 0) {
            float wx = my * fx + mx * fy, wy = my * fy - mx * fx, wl = sqrtf(wx * wx + wy * wy);
#define FLR(cx, cy) (ng_near(v3(me.x + (cx) * 0.6f, me.y + (cy) * 0.6f, me.z - 1.2f), 0.45f, 2.4f) >= 0 && ng_near(v3(me.x + (cx) * 1.2f, me.y + (cy) * 1.2f, me.z - 1.2f), 0.5f, 2.4f) >= 0)
            if (wl > 0.05f && !FLR(wx / wl, wy / wl) && !machine_under(v3(me.x + wx / wl, me.y + wy / wl, me.z), me.z, now)) {
                static DWORD bent; float a0 = atan2f(wy, wx), a1 = 0; int t, ok = 0;
                for (t = 1; t <= 14 && !ok; t++) { a1 = a0 + ((t & 1) ? 0.4f : -0.4f) * ((t + 1) / 2); ok = FLR(cosf(a1), sinf(a1)); }
                wx = ok ? cosf(a1) * wl : 0; wy = ok ? sinf(a1) * wl : 0;
                mx = wx * fy - wy * fx; my = wx * fx + wy * fy; s_jump_until = 0;
                if (now - bent > 5000) bot_log("[BOT] pit: no floor ahead at %.1f %.1f %.1f: %s\n", me.x, me.y, me.z, ok ? "round it" : "standing");
                bent = now;
            }
#undef FLR
        }
        if (s_solo && now - s_slow_t < 150) k *= 0.45f;
        s_out_stick[0] = stick(mx * k);
        s_out_stick[1] = stick(my * k);
        /* openings: a ray straight down 0.9 ahead (the game thread casts it); no floor within ~1.6 under the
         * feet there means a hole or a ledge. Stop, unless the leader went down there (below it and the trail
         * leads down). */
        {
            float wx = my * fx + mx * fy, wy = my * fy - mx * fx, wl = sqrtf(wx * wx + wy * wy);
            if (wl > 0.2f) {
                V3 p, q;
                int hole, deep, under;
                DWORD at;
                wx /= wl; wy /= wl;
                p.x = me.x + wx * EDGE_AHEAD; p.y = me.y + wy * EDGE_AHEAD; p.z = me.z + 0.9f;   /* above a stair step */
                q = p; q.z = me.z - 1.6f;
                EnterCriticalSection(&s_los_cs);
                s_probe_from = p; s_probe_to = q; s_probe_self = mine_idx; s_probe_ask_t = now;
                s_probe_me = v3(me.x, me.y, me.z + 0.9f);
                hole = s_probe_hole; deep = s_probe_deep; under = s_probe_under; at = s_probe_ans_t;
                LeaveCriticalSection(&s_los_cs);
                /* the answer is for where it looked a tick ago: good enough when it still heads the same way */
                if (hole && NO_EDGE_OK && now - at < 250 && now >= s_probe_off_until) {
                    int k, oldest = 0, dirs = 0;
                    for (k = 0; k < 3; k++) {
                        if (s_hole_dir_t[k] < s_hole_dir_t[oldest]) oldest = k;
                    }
                    s_hole_dir_t[oldest] = now; s_hole_dir_v[oldest].x = wx; s_hole_dir_v[oldest].y = wy;
                    for (k = 0; k < 3; k++) {
                        int j, apart = 1;
                        if (now - s_hole_dir_t[k] > 3000) continue;
                        for (j = 0; j < k; j++)
                            if (now - s_hole_dir_t[j] <= 3000 && s_hole_dir_v[j].x * s_hole_dir_v[k].x + s_hole_dir_v[j].y * s_hole_dir_v[k].y > 0.5f) apart = 0;
                        dirs += apart;
                    }
                    if (dirs >= 3 && !(s_mp && deep && ng_on() && ng_near(me, 1.6f, 0.9f) >= 0)) {
                        s_probe_off_until = now + 5000;
                        memset(s_hole_dir_t, 0, sizeof s_hole_dir_t);
                        bot_log("[BOT] no floor found in three directions: the floor here must be an object; not probing for 5 s\n");
                    }
                }
                if (hole && NO_EDGE_OK && now - at < 250 && now >= s_probe_off_until && wx * s_probe_dir.x + wy * s_probe_dir.y > 0.7f) {
                    int drop_ok = leader && lead.z < me.z - 1.0f && (!s_trail_n || s_trail[0].z < me.z - 0.4f);
                    /* the ray only sees level geometry: a lift platform (a machine) under that spot is floor */
                    if (!drop_ok && machine_under(p, me.z, now)) drop_ok = 1;
                    if (s_solo && now - s_sw_drop_t < 300) drop_ok = 1;      /* over a ledge on purpose */
                    if (s_solo && fore_plat(p, me)) drop_ok = 1;      /* High Charity's round platforms: machines the look down can't see */
                    /* ...and so is a floor made of objects (scenery walkways, rubble): where the leader walked at
                     * about this height is floor, whatever the ray says */
                    for (i = 0; !drop_ok && i < s_trail_n; i++)
                        if (dist2d(s_trail[i], p) < 1.2f && fabsf(s_trail[i].z - me.z) < 0.6f) drop_ok = 1;
                    if (!drop_ok && leader && dist2d(lead, p) < 1.5f && fabsf(lead.z - me.z) < 0.6f) drop_ok = 1;
                    /* on the scanned floor's way: the drops on it are meant */
                    /* multiplayer: over the lip already, the look under its own feet finds nothing either (7 of 10 falls on Ascension
                     * began that way): the scanned floor it came from is right there, so back on to it */
                    int rim = s_mp && deep && ng_on() && !(s_route_used && now - s_ng_follow_t < 300) && ng_near(v3(p.x, p.y, me.z - 1.0f), 0.6f, 2.4f) < 0 &&
                              !machine_under(p, me.z, now) ? ng_near(me, 1.6f, 0.9f) : -1;
                    int brink = s_solo && deep && foes_end() && ng_on() && ng_near(v3(p.x, p.y, me.z - 1.0f), 0.45f, 2.2f) < 0;      /* nothing to land on for a long way down (Gravemind's prison) */
                    if (!drop_ok && s_route_used && now - s_ng_follow_t < 300 && !brink) drop_ok = 1;
                    if (!drop_ok && s_solo && ng_on() && ng_near(v3(p.x, p.y, me.z + 1.2f), 0.7f, 0.9f) >= 0) drop_ok = 1;      /* a step up: the look down began inside it (Gravemind, the sunken floor under the shaft, 2026-12-29) */
                    if (!drop_ok && s_solo && !brink) {       /* floor on its own scan up to 3.2 below: a drop, not a hole */
                        int nn = ng_near(v3(p.x, p.y, me.z - 1.6f), 0.7f, 1.6f);
                        if (nn >= 0) drop_ok = 1;
                    }
                    /* on a learned route: a player walked from here to its next point, so the floor is there */
                    if (!drop_ok && s_route_used && s_route_b >= 0 && s_route_b < s_nav_n &&
                        seg_dist2d(p, me, v3(s_nav[s_route_b].x, s_nav[s_route_b].y, 0)) < 1.2f &&
                        s_nav[s_route_b].z > me.z - 2.0f) drop_ok = 1;
                    if (!drop_ok && under && !((s_solo || s_mp) && ng_on() && ng_near(me, 0.7f, 0.7f) >= 0)) {      /* its own scan has the floor here and none there: a bridge's edge */
                        static DWORD said;
                        drop_ok = 1;
                        if (now - said > 10000) { said = now; bot_log("[BOT] floor check: no floor seen even under its own feet at %.1f %.1f (an object floor): not trusting it here\n", me.x, me.y); }
                    }
                    /* ...and where a player walked (route map) or an enemy stood, at about this height: the ray skips
                     * objects, so rubble and scenery floors read as holes (2026-12-06 Outskirts, by the Hunter door) */
                    if (!drop_ok && s_mem_on && (i = nav_find(v3(p.x, p.y, me.z), 0.8f, 0.6f)) >= 0 && !(s_nav_sky_n && s_nav_sky[i])) drop_ok = 1;
                    for (i = 0; !drop_ok && i < s_spot_n; i++)
                        if (s_spots[i].kind == SPOT_ENEMY && dist2d(v3(s_spots[i].x, s_spots[i].y, 0), v3(p.x, p.y, 0)) < 1.5f &&
                            fabsf(s_spots[i].z - me.z) < 0.8f) drop_ok = 1;
                    if (rim >= 0) drop_ok = 0;      /* a pit (Ascension) */
                    if (brink && !fore_plat(p, me) && !(now - s_sw_drop_t < 300) && !(fabsf(me.y + 172.0f) < 3.0f && me.x > -72.0f) && !machine_under(p, me.z, now)) drop_ok = 0;      /* whatever was seen there once: in the air, on the way down (the cars' docks apart) */
                    /* leading: floor within 5 under the feet is a drop it survives (the walkthrough's "jump off the
                     * building" on Outskirts), unless it fell or died near there before */
                    /* ...but not a side-step out of the other player's line of fire, and not when its next route point
                     * is up here: on The Arbiter's walkway the lane side-step walked it off the edge (auto110) */
                    /* multiplayer too (2026-12-20 Land Grab on Ascension: both red bots spent the match on their
                     * spawn walkway, every way to the territories a short drop: red 0, blue 215) */
                    if (!drop_ok && (s_mode == BOT_LEAD || s_mp) && !deep && !lane_now &&
                        !(s_route_used && s_route_b >= 0 && s_route_b < s_nav_n && s_nav[s_route_b].z > me.z - 1.0f)) {
                        int k, bad = 0;
                        for (k = 0; k < s_spot_n; k++)
                            /* deathmatch: deaths are gunfire, not falls (2026-12-07 Ivory Tower: death spots all over
                             * the upper floor kept bot 4 boxed in a nook ringed by 1-2 drops for 2 minutes): falls only */
                            if ((s_spots[k].kind == SPOT_FALL || (s_spots[k].kind == SPOT_DEATH && !DMK)) &&
                                dist2d(v3(s_spots[k].x, s_spots[k].y, s_spots[k].z), p) < 3.0f && s_spots[k].z < me.z + 1.0f) bad = 1;
                        if (!bad) {
                            static DWORD said;
                            drop_ok = 1;
                            if (now - said > 4000) { said = now; bot_log("[BOT] a drop of under 5 at %.1f %.1f: stepping down\n", p.x, p.y); }
                        }
                    }
                    if (!drop_ok && DMK && !deep) {
                        /* held up at the same opening for 12 s: try it (2026-12-20 CTF on Beaver Creek: all four bots
                         * spent the match at a 2 m drop in front of the red base, the route's next point counted as
                         * "up here", and never got the flag). A fall or death there goes in the map memory, which
                         * keeps it off next time; a way down that works becomes route like any walk */
                        static DWORD held_t, held_last;
                        static V3 held_at;
                        int k, bad = 0;
                        if (!held_t || now - held_last > 3000 || dist2d(held_at, me) > 3.0f) { held_t = now; held_at = me; }
                        held_last = now;
                        for (k = 0; k < s_spot_n; k++)
                            if (s_spots[k].kind == SPOT_FALL && dist2d(v3(s_spots[k].x, s_spots[k].y, 0), v3(p.x, p.y, 0)) < 3.0f &&
                                s_spots[k].z < me.z + 1.0f) bad = 1;
                        if (!bad && now - held_t > 12000) {
                            static DWORD said;
                            drop_ok = 1;
                            if (now - said > 4000) { said = now; bot_log("[BOT] held up at this opening for %lu s: trying the drop at %.1f %.1f (a fall here is remembered)\n", (unsigned long)((now - held_t) / 1000), p.x, p.y); }
                        }
                    }
                    if (!drop_ok) {
                        s_hole_at = p; s_hole_at_t = now;
                        s_lead_blocked_t = now; s_hole_stop_t = now;
#if 1   /* every bot: does nothing on a map without a .nav file */
                        if (NAVMAP) s_noapproach_until = now + 6000, s_follow_route_until = now + 8000;      /* round it, or by a jump */
#endif
                        s_out_stick[0] = s_out_stick[1] = 0;
                        s_jump_until = 0;
                        if (rim >= 0 && under) {
                            static DWORD said;
                            V3 b = ng_v(rim);
                            float bx = b.x - me.x, by = b.y - me.y, bl = sqrtf(bx * bx + by * by);
                            if (bl > 0.1f) { bx /= bl; by /= bl; s_out_stick[0] = stick(bx * fy - by * fx); s_out_stick[1] = stick(bx * fx + by * fy); }
                            if (now - said > 4000) { said = now; bot_log("[BOT] on the lip at %.1f %.1f %.1f: back on to the floor\n", me.x, me.y, me.z); }
                        }
                        if (now - s_hole_log > 2000) {
                            s_hole_log = now;
                            bot_log("[BOT] opening ahead at %.1f %.1f (no floor under %.1f): not stepping in\n", p.x, p.y, q.z);
                        }
                    }
                }
                s_probe_dir.x = wx; s_probe_dir.y = wy;
            }
        }
        /* stuck: moved less than 0.2 in 1.2 s while trying to walk */
        if (s_solo && now - s_life_t < 2000) { s_stuck_t = now; s_stuck_pos = me; }      /* just put back at a save: not on its feet yet */
        if (moving == 1 && now - s_stuck_t > 1200) {
            if (dist3d(me, s_stuck_pos) < 0.2f && now >= s_unstick_until && now - s_hole_stop_t < 400) {
                /* not stuck: it stopped itself at an opening. 2026-12-09 a test PC: 2,142 of 7,356 "stuck" came right after
                 * "opening ahead", each answered by a jump (toward the opening!). Side-step and back off a little, no
                 * jump, not counted as a stuck spot */
                static DWORD said;
                s_hole_side ^= 1;
                s_unstick_until = now + 700; s_unstick_dir = s_hole_side ? 1.0f : -1.0f; s_unstick_fwd = -0.4f;
#if 1   /* every bot: does nothing on a map without a .nav file */
                if (NAVMAP && s_route_used) { nav_edge_fail(s_route_a, s_route_b); s_route_n = 0; }   /* this link ends at a drop: another way */
#endif
                if (now - said > 4000) { said = now; bot_log("[BOT] held up by an opening: side-stepping (no jump)\n"); }
            } else if (dist3d(me, s_stuck_pos) < 0.2f && now >= s_unstick_until) {
                /* a ledge the leader hopped up wants a jump straight ahead; then a jump to each side; then back up */
                static const float side[4] = { 0, 1, -1, 0 }, ahead[4] = { 1, 0.3f, 0.3f, -1 };
                static const char *what[4] = { "jumping forward", "jumping right", "jumping left", "backing up" };
                /* a stuck spot it knows: first the move that got it out last time */
                int learned = s_stuck_tries == 0 ? mem_escape(me) : -1;
                static V3 rep_at; static DWORD rep_t; static int rep_n;      /* campaign: the same place again within a minute: what "worked" did not get it past (Gravemind, a sill before the Mausoleum: backed off 14 times in 2 min, over it with the first jump) */
                int k;
                if (s_solo && s_stuck_tries == 0) {
                    if (now - rep_t < 60000 && dist3d(me, rep_at) < 2.0f) rep_n++; else { rep_n = 0; rep_at = me; }
                    rep_t = now;
                    if (rep_n & 1) learned = -1;
                }
                k = learned >= 0 ? learned : s_stuck_tries & 3;
                if (s_solo && ng_on() && k != 3) {      /* nothing there to land on: no hop that way (off Metropolis' walkway, 2026-12-25) */
                    float hx = ahead[k] * cosf(yaw) + side[k] * sinf(yaw), hy = ahead[k] * sinf(yaw) - side[k] * cosf(yaw), hl = sqrtf(hx * hx + hy * hy);
                    if (ng_near(v3(me.x + hx / hl * 1.2f, me.y + hy / hl * 1.2f, me.z - 1.0f), 0.6f, 2.2f) < 0 ||
                        (foes_end() && ng_near(v3(me.x + hx / hl * 2.8f, me.y + hy / hl * 2.8f, me.z - 0.2f), 0.6f, 2.4f) < 0 && ng_near(v3(me.x + hx / hl * 2.0f, me.y + hy / hl * 2.0f, me.z + 1.4f), 0.6f, 0.9f) < 0)) k = 3;      /* a jump on the run goes 2.5 to 3 */
                }
                s_stuck_tries++;
                if (s_solo && ng_on() && s_route_used && s_stuck_tries == 1) {     /* a door or a crate right ahead, or the same spot again: a wall from now on */
                    static V3 last; static DWORD last_t;
                    if (ng_obj_ahead() || (now - last_t < 25000 && dist3d(me, last) < 1.0f)) { ng_stuck(now); s_unstick_until = now + 400; s_unstick_fwd = -1; }
                    last = me; last_t = now;
                }
                if (s_nav_fixed && s_route_used) { nav_edge_fail(s_route_a, s_route_b); s_route_n = 0; }   /* 3 times: another way this match */
                s_lead_blocked_t = now;
                s_unstick_until = now + (k == 3 ? 900 : 700); s_unstick_dir = side[k]; s_unstick_fwd = ahead[k];
                if (k != 3) s_jump_until = now + 250;
                bot_log("[BOT] stuck at %.2f %.2f %.2f, %s%s\n", me.x, me.y, me.z, what[k], learned >= 0 ? " (what worked here before)" : "");
                s_last_k = k; s_last_k_at = me;
                if (s_solo && s_stuck_tries == 2) ng_draw(me, now);
                if (s_stuck_tries == 2) {                       /* stuck for real (2nd try) */
                    s_run_stucks++; s_mem_stucks++; mem_spot(SPOT_STUCK, me);
                    if (s_route_used) nav_edge_fail(s_route_a, s_route_b);
                } else if (s_stuck_tries > 2 && (s_stuck_tries - 2) % 4 == 0 && s_route_used) {
                    /* still stuck on the same link (it rocks between two points 0.4 apart, so the stuck run never
                     * ends): charge the link again, so after 3 the route map drops it. auto112, The Arbiter: the floor
                     * link under the walkway's end (111.7 4.1 -> 115.4 2.5) got 32 stuck counts but 0 link failures */
                    nav_edge_fail(s_route_a, s_route_b);
                }
                if (s_stuck_tries >= 2 && s_mode == BOT_AUTO && mode == BOT_ATTACK) s_noapproach_until = now + 8000;
                if (s_stuck_tries >= 2 && mode != BOT_ATTACK) s_follow_route_until = now + 10000;
            } else if (dist3d(me, s_stuck_pos) > 1.5f && now >= s_unstick_until + 600) {
                /* real progress (a walk covers ~2.7 units in 1.2 s), not the hop of an unstick move: start over */
                if (s_last_k >= 0 && s_stuck_tries > 0) mem_escape_worked(s_last_k_at, s_last_k);
                s_last_k = -1;
                s_stuck_tries = 0;
            }
            s_stuck_pos = me; s_stuck_t = now;
        }
    } else {
        s_stuck_pos = me; s_stuck_t = now;
    }
#if 1   /* every bot: does nothing on a map without a .nav file */
    {   /* the learned route goes up a ledge: players jumped there, and those points were learned in the air */
        static float z0; static DWORD zt, jt; static int flat;
        if (now - zt >= 200) { flat = now - zt < 400 && fabsf(me.z - z0) < 0.04f; z0 = me.z; zt = now; }
        if (BOT_RM && moving && !in_vehicle && !s_nav_fixed && s_route_used && s_route_b >= 0 && s_route_b < s_nav_n && flat && now - jt > 1000) {
            NavNode *q = &s_nav[s_route_b];
            float rise = q->z - me.z, dd = dist2d(v3(q->x, q->y, 0), v3(me.x, me.y, 0));
            if (rise > 0.5f && rise < 1.6f && dd < 1.4f) {
                jt = now; s_route_jump_until = now + 250; s_unstick_until = 0;
                bot_log("[BOT] route: jumping up to %.1f %.1f %.1f (%.1f higher, %.1f away)\n", q->x, q->y, q->z, rise, dd);
            }
        }
        if (now < s_route_jump_until) s_out_analog |= 1;
    }
    if (BOT_RM && now < s_jump_until && s_probe_hole && now - s_probe_ans_t < 1500) s_jump_until = now;     /* no jump beside a drop */
#endif
    /* multiplayer: the last word on the stick, whoever moved it: no step to where the scanned floor ends over a pit. On the floor map's
     * way the looks above are off, and the ways out of a stuck spot come after them: 8 of 8 falls (Lockout, Ascension, 2026-12-30) */
    if (s_mp && ng_on() && !in_vehicle && !s_vt_t && now - s_ng_drop_t > 400 && ng_near(me, 0.7f, 0.7f) >= 0) {
        float ox = s_out_stick[0] / 32767.0f, oy = s_out_stick[1] / 32767.0f, jfx = cosf(yaw), jfy = sinf(yaw);
        float wx = oy * jfx + ox * jfy, wy = oy * jfy - ox * jfx, wl = sqrtf(wx * wx + wy * wy);
#define FLR(cx, cy) step_lands(me, cx, cy)
        if (wl > 0.15f && !FLR(wx / wl, wy / wl) && !machine_under(v3(me.x + wx / wl * 0.8f, me.y + wy / wl * 0.8f, me.z), me.z, now)) {
            static DWORD said; float a0 = atan2f(wy, wx), a1 = 0; int t, ok = 0;
            for (t = 1; t <= 14 && !ok; t++) { a1 = a0 + ((t & 1) ? 0.4f : -0.4f) * ((t + 1) / 2); ok = FLR(cosf(a1), sinf(a1)); }
            wx = ok ? cosf(a1) * wl : 0; wy = ok ? sinf(a1) * wl : 0;
            s_out_stick[0] = stick(wx * jfy - wy * jfx); s_out_stick[1] = stick(wx * jfx + wy * jfy); s_jump_until = now;
            if (now - said > 4000) { said = now; bot_log("[BOT] pit: held at %.1f %.1f %.1f (%s): %s\n", me.x, me.y, me.z, now - s_ng_follow_t < 300 ? "on the floor map's way" : "another move", ok ? "along the edge" : "standing"); }
        }
#undef FLR
    }
    static V3 s_jp; static DWORD s_jpt; static float jx, jy;
    if (now - s_jpt > 60) { if (now - s_jpt < 400) { jx = me.x - s_jp.x; jy = me.y - s_jp.y; } else jx = jy = 0; s_jp = me; s_jpt = now; }
    if (s_mp && now < s_jump_until && ng_on() && !in_vehicle) {      /* multiplayer: no jump that comes down in a pit (Lockout, Ascension) */
        float ox = s_out_stick[0] / 32767.0f, oy = s_out_stick[1] / 32767.0f, wx, wy, wl, jfx = cosf(yaw), jfy = sinf(yaw); int jk, pit = 0;
        wx = oy * jfx + ox * jfy; wy = oy * jfy - ox * jfx; wl = sqrtf(wx * wx + wy * wy);
        if (wl < 0.2f) { wx = jx; wy = jy; wl = sqrtf(wx * wx + wy * wy); }
        if (wl > 0.05f) {
            wx /= wl; wy /= wl;
            for (jk = 1; jk <= 3; jk++) if (ng_near(v3(me.x + wx * jk, me.y + wy * jk, me.z - 1.2f), 0.7f, 2.8f) < 0) pit++;
            if (pit >= 2 && ng_near(me, 1.2f, 1.0f) >= 0 && !(s_route_used && now - s_ng_follow_t < 300)) {
                static DWORD said;
                s_jump_until = now;
                if (now - said > 4000) { said = now; bot_log("[BOT] pit: no jump at %.1f %.1f %.1f: nothing to land on\n", me.x, me.y, me.z); }
            }
        }
    }
    if (now < s_jump_until) s_out_analog |= 1;          /* A: jump */

    /* deathmatch, a seat with no gun (a Warthog's driver): the vehicle's record (vval: damage a second, what the bots
     * rank vehicle kinds by) only counted seconds of firing, so a kind that can't shoot never got one and stayed at
     * the guide's starting value. The user, 2026-12-08: in free-for-all a Warthog alone can only run people over or
     * get away. Now the seconds with an enemy in view count too, and damage only from running them over (the target
     * losing health within 5 of the vehicle): a Warthog that hurts nobody sinks, one that runs people down rises. */
    if (s_mp && in_vehicle && LEARN_ON && target && target->d < 35.0f && target->los == 1) {
        uint32_t vo = object_ptr(vehicle), vt = vo ? MEM32(vo) : 0;
        static DWORD rl_last;
        static uint32_t rl_unit = 0xFFFFFFFFu;
        static float rl_hp;
        if (vo && seat_nogun(vt, seat_role(mine, vo, NULL, NULL))) {
            VVal *vv = fight_learns() ? vval_get(vt, 1) : NULL;
            float hp = MEMF(target->obj + 0xF0) + MEMF(target->obj + 0xEC);
            if (vv) {
                if (now - rl_last < 300) vv->secs += (now - rl_last) / 1000.0f;
                if (target->unit == rl_unit && hp < rl_hp - 0.02f && target->d < 5.0f) {
                    vv->dmg += rl_hp - hp;
                    bot_log("[BOT] memory: ran into %08X with %08X (%.2f damage; %.1f in %.0f s with no gun)\n", target->unit, vt,
                            rl_hp - hp, vv->dmg, vv->secs);
                }
                s_mem_dirty = 1;
            }
            rl_unit = target->unit; rl_hp = hp; rl_last = now;
        }
    }
    /* ---- fire ---- */
    if (target && now >= s_throw_until && (mode != BOT_REGROUP || target->d < 5.0f)) {
        float tol = in_vehicle ? SET(S_GUNF) : 1.0f, dd = target->d > 0.5f ? target->d : 0.5f;
        float ty = SET(S_FIREY) * tol, tp = SET(S_FIREP) * tol;
        float wy = atanf(0.45f / dd), wp = atanf(0.6f / dd);   /* a body is ~0.9 wide, ~1.2 tall: fire when on it */
        if (wy > ty) ty = wy;
        if (wp > tp) tp = wp;
        if (s_solo && enemy_kind(target->obj) == EK_DRONE) { float w = SPRAYS(s_cur_wk) ? 0.9f : 0.55f; ty = tp = atanf(w / dd); if (ty < 0.05f) ty = tp = 0.05f; }    /* quick fliers: near enough is good */
        else if (s_solo && !in_vehicle && dd > 8.0f) { ty = atanf(0.38f / dd); tp = atanf(0.5f / dd); }      /* far off: on the body or not at all */
        if (s_solo && s_head_aim) { ty = atanf(0.32f / dd); tp = atanf(0.28f / dd); if (ty < 0.045f) ty = 0.045f; if (tp < 0.07f) tp = 0.07f; }      /* near the head; the game pulls a close shot onto it */
        if (s_solo && in_vehicle && s_ng_tank) {        /* a tank: a shell every few seconds, so only when it lies on; the Scorpion's machine gun beside it (left trigger: a Wraith's boost) all along */
            ty = atanf(0.8f / dd); tp = atanf(0.8f / dd);
            if (s_ng_tank == 1 && dd < 45.0f && target->los == 1 && fabsf(yerr) < 0.05f + atanf(0.8f / dd) && fabsf(perr) < 0.05f + atanf(0.8f / dd)) s_coax_t = now + 200;
        }
        s_fire_chances++;
        if (fabsf(yerr) < ty && fabsf(perr) < tp) {
            int fire = 1;
            /* not tested yet: aim, but no shot until the game says it is in view (2026-12-06: Captain shot walls on
             * Outskirts at new targets within 12 before the answer came) */
            if (SET(S_LOS) != 0 && target->los != 1) fire = 0;
            /* the sword is a melee weapon: no trigger (melee below); "firing" it at range hit air, and 4 s of that
             * made it drop the target as "shots blocked" */
            if (sword) fire = 0;
            if (s_mp && now < s_react_until) fire = 0;   /* reaction time (the skill level) */
            if (in_vehicle) {
                uint32_t vo = object_ptr(vehicle), vt = vo ? MEM32(vo) : 0;
                int role = vo ? seat_role(mine, vo, NULL, NULL) : -1;
                if (vo && seat_nogun(vt, role)) fire = 0;       /* the horn: no use */
                else if (vo && LEARN_ON && target->d < 35.0f && target->los)
                    fire_trial(vt, role, target->obj, vehicle_others(vehicle, mine_idx) == 0, now);
            }
            if (fire) {
                float hp = MEMF(target->obj + 0xF0) + MEMF(target->obj + 0xEC);
                s_out_analog |= 0x80; s_fire_ticks++;   /* right trigger: fire */
                if (now >= s_proj_until || s_proj_key != s_aim_key) { s_proj_seen_n = 0; s_proj_key = s_aim_key; }
                s_proj_until = now + 400;
                if (in_vehicle) {
                    static DWORD vv_last, vv_said;
                    VVal *vv = fight_learns() ? vval_get(s_aim_key, 1) : NULL;
                    if (vv) {
                        if (now - vv_last < 300) vv->secs += (now - vv_last) / 1000.0f;
                        if (target->unit == s_hurt_unit && hp < s_hurt_hp - 0.02f) vv->dmg += s_hurt_hp - hp;
                        s_mem_dirty = 1;
                        if (now - vv_said > 60000 && vv->secs >= 20.0f) {
                            vv_said = now;
                            bot_log("[BOT] memory: vehicle %08X does %.2f damage a second of firing (%.0f s)\n", vv->tag, vv->dmg / vv->secs, vv->secs);
                        }
                    }
                    vv_last = now;
                }
                if (target->unit != s_hurt_unit) { s_hurt_unit = target->unit; s_hurt_hp = hp; s_hurt_ms = 0; s_hurt_last = now; }
                else if (hp < s_hurt_hp - 0.02f) {
                    if (in_vehicle && target->at.z - eye.z > 2.0f && atan2f(target->at.z - eye.z, dist2d(target->at, eye)) > 0.6f) {
                        VSide *hv = vside_get(MEM32(object_ptr(vehicle)), 4, 1);
                        if (hv && hv->ok[0] < 60000) { hv->ok[0]++; s_mem_dirty = 1; }
                    }
                    s_hurt_hp = hp; s_hurt_ms = 0; s_hurt_last = now;
                }
                else {
                    if (hp > s_hurt_hp) s_hurt_hp = hp;
                    if (now - s_hurt_last < 300) s_hurt_ms += now - s_hurt_last;
                    s_hurt_last = now;
                    if (s_solo && s_hurt_ms > 2000 && now >= s_solo_in) {
                        s_solo_in = now + 3000;
                        bot_log("[BOT] fight: 2 s of shots did nothing at %.1f: going nearer\n", target->d);
                        if (!in_vehicle && target->d < 8.0f && fabsf(target->at.z - me.z) > 0.4f && ++s_lip_n >= 2) { s_lip_n = 0; s_lip_until = now + 4000; bot_log("[BOT] fight: they hit the edge between us: up to its level\n"); }
                    }
                    if (s_hurt_ms > (s_solo ? 8000u : 4000u)) {
                        if (in_vehicle && target->at.z - eye.z > 2.0f && atan2f(target->at.z - eye.z, dist2d(target->at, eye)) > 0.6f) {
                            VSide *hv = vside_get(MEM32(object_ptr(vehicle)), 4, 1);
                            if (hv && hv->fail[0] < 60000) {
                                hv->fail[0]++; s_mem_dirty = 1;
                                bot_log("[BOT] memory: vehicle %08X: a target high up was not hurt (%d hurt, %d not)\n", hv->tag, hv->ok[0], hv->fail[0]);
                            }
                        }
                        target_no_effect(target->unit, target->d, now); s_hurt_ms = 0; s_hurt_unit = 0xFFFFFFFFu;
                    }
                }
            }
        }
#ifdef H2_BOT_REMOTE
        if (!in_vehicle && s_cur_wk >= 0 && remote_single(s_wk[s_cur_wk].key) && now % 200 >= 100) s_out_analog &= ~0x80;
#else
        /* one shot a pull: let go in between (held, 24 shots a minute). In multiplayer too: there a held battle rifle
         * fired one burst and then about one every 10-20 s (2026-12-29, both teams) */
        if ((s_newf || s_mp) && !in_vehicle && s_cur_wk >= 0 && now % 200 >= 100) {
            const char *k = s_wk[s_cur_wk].key;
            if (!strcmp(k, "magnum") || !strcmp(k, "plasma_pistol") || !strcmp(k, "covenant_carbine") || !strcmp(k, "sniper_rifle") || !strcmp(k, "beam_rifle") ||
                !strcmp(k, "battle_rifle") || !strcmp(k, "brute_shot") || (s_solo && !strcmp(k, "shotgun")) /* held: 29 a minute, with gaps 39 (223 shots, 2026-12-28) */)
                s_out_analog &= ~0x80;
        }
        if (s_solo && now - s_aboard_t < 1500) {      /* the duels on the Scarab, closely */
            static DWORD dt; uint32_t di, dw = current_weapon(mine, &di);
            if (now - dt > 300) { dt = now; bot_log("[BOT] duel: %.1f away, its shield %.2f body %.2f, mine %.2f %.2f, off %.2f %.2f, %d in it, trigger %d, sight %d\n", target->d, MEMF(target->obj + 0xF0), MEMF(target->obj + 0xEC), MEMF(mine + 0xF0), MEMF(mine + 0xEC), yerr, perr, dw ? (int16_t)MEM16(dw + 0x22C) : -1, (s_out_analog & 0x80) != 0, target->los); }
        }
        if (s_newm && !in_vehicle && s_cur_wk >= 0 && !strcmp(s_wk[s_cur_wk].key, "shotgun")) {      /* empty: four shells in before the next shot (held, it went shell by shell), unless one is upon it */
            static int fill; uint32_t gi, gw = current_weapon(mine, &gi);
            int in = gw ? (int16_t)MEM16(gw + 0x22C) : 0, more = gw ? (int16_t)MEM16(gw + 0x22A) : 0;
            if (in == 0 && more > 0) fill = 1; else if (in >= 4 || more <= 0) fill = 0;
            if ((fill && !(in > 0 && target->d < 2.5f)) || target->d > 8.0f) s_out_analog &= ~0x80;
        }
        if ((s_newf || s_mp) && !in_vehicle && s_cur_wk >= 0 && !strcmp(s_wk[s_cur_wk].key, "beam_rifle")) {
            /* two quick shots overheat it. In multiplayer the next one waits for the gun's heat (+0x180, 1.0 is overheated)
             * to fall: 69 shots a minute and none overheated (one a second: 48; a pull every 0.2 s: 59, over a third of them
             * overheated it; four bots on Lockout, 2026-12-29) */
            uint32_t bi, bw = current_weapon(mine, &bi);
            if (s_mp ? bw && MEMF(bw + 0x180) > 0.2f : now % 1000 >= 200) s_out_analog &= ~0x80;
        }
#endif
        if (!in_vehicle && s_dry_t) {   /* every gun empty: no trigger (2026-12-06: Chief "fired" an empty SMG for minutes) */
            static DWORD said;
            s_out_analog &= ~0x80;
            if (now - said > 15000) { said = now; bot_log("[BOT] every weapon empty: not firing (melee and a pickup only)\n"); }
        }
        if (s_solo && !in_vehicle && enemy_kind(target->obj) == EK_HUNTER && now - s_hb_t < 300 && s_hb_beh < -0.35f && target->d < 1.7f && fabsf(yerr) < 0.4f && now - s_melee_press > 950 && s_dry_t) {      /* 8 of 8 punches did nothing (2026-12-26): only with every gun empty */
            s_melee_press = now;       /* into its bare back */
            bot_log("[BOT] hunter: melee from behind at %.1f, its body %.2f\n", target->d, MEMF(target->obj + 0xEC));
        }
        if (!in_vehicle && enemy_kind(target->obj) != EK_HUNTER) {   /* B: melee (its distance learned, fight_melee); never a Hunter */
            int nofire; uint32_t swi;
#ifdef H2_BOT_REMOTE
            nofire = 0;
            if (target->d < 1.05f && fabsf(yerr) < 0.35f)
#endif
            if (s_newf && sword_in(current_weapon(mine, &swi)) && (fabsf(yerr) > 0.2f || target->los != 1 || flood_bomb(target->obj))) nofire = 1;      /* the lunge goes where it looks */
            else if (DRY_RUN && now - s_dry_run < 7600) ;      /* a blow ends the camouflage */
            else if (fight_melee(mine, target, &nofire, now)) s_melee_press = now;
            if (NEEDLES && target->los == 1 && target->d < 1.9f && !s_push_t) nofire = 1;
            if (nofire) s_out_analog &= ~0x80;
        }
    }

    if (s_solo && in_vehicle && now - s_dive_trig < 120) s_out_analog |= 0x80;
    if (s_solo && !in_vehicle && s_boss_hold && now - s_boss_hold < 250) s_out_analog &= ~0x80;
    if (s_solo && !in_vehicle && !target && now - s_face_fire < 250 && fabsf(wrap(atan2f(s_face_at.y - eye.y, s_face_at.x - eye.x) - yaw)) < 0.05f && fabsf(atan2f(s_face_at.z - eye.z, dist2d(s_face_at, eye)) - pitch) < 0.06f && (SPRAYS(s_cur_wk) || now % 260 < 150)) s_out_analog |= 0x80;
    /* ---- weapon: reload out of combat, switch from an empty one ---- */
    if (!in_vehicle) {
        uint32_t widx, w = current_weapon(mine, &widx);
        if (w) {
            int loaded = (int16_t)MEM16(w + 0x22C), unloaded = (int16_t)MEM16(w + 0x22A);
            if (widx != s_wpn_obj) { s_wpn_obj = widx; s_wpn_max = loaded > mag_of(MEM32(w)) ? loaded : mag_of(MEM32(w)); }
            if (loaded > s_wpn_max) s_wpn_max = loaded;
            if (loaded > 0) mag_seen(MEM32(w), loaded);
            if (s_wpn_max > 0 && now - s_visible_t > 1500 && unloaded > 0 && loaded < s_wpn_max * SET(S_RELOAD) &&
                now - s_reload_t > 3000) {
                s_reload_t = now;
                bot_log("[BOT] reloading (%d of %d in the magazine, %d more)\n", loaded, s_wpn_max, unloaded);
            }
            if ((s_wpn_max > 0 || energy_named(MEM32(w)) || !sword_in(w)) && loaded == 0 && unloaded == 0 && weapon_rounds(w) == 0 && now - s_switch_t > 3000 && (now >= s_solo_swap || (s_boss_t && now - s_boss_t < 1000)) &&
                !(s_solo && !(s_boss_t && now - s_boss_t < 1000) && s_pick_want && s_pick_idx != NONE_IDX && now - s_pick_t < 15000)) {      /* the empty one is out to be changed: not back to the good one on the way (it dropped a rifle with 108 rounds) */
                int k, other = 0;
                for (k = 0; k < 4; k++) {
                    uint32_t o = MEM32(mine + 0x218 + k * 4);
                    /* only to one with rounds (or an energy weapon): 2026-12-05 Chief, both dry, switched every 3 s */
                    if (o != NONE_IDX && o != widx && object_ptr(o) &&
                        (weapon_rounds(object_ptr(o)) > 0 || (!mag_of(MEM32(object_ptr(o))) && !energy_named(MEM32(object_ptr(o)))))) other = 1;
                }
                if (other) { s_switch_t = now; bot_log("[BOT] weapon empty: switching\n"); }
            }
            s_maus_rod = 0;
            if (s_solo && s_boss_t && now - s_boss_t < 500 && !strstr(tag_name(MEM32(w)), "carbine") && now - s_switch_t > 1500) {      /* Tartarus across the platform: the carbine reaches him */
                int k;
                for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4), oo; if (o != NONE_IDX && o != widx && (oo = object_ptr(o)) && strstr(tag_name(MEM32(oo)), "carbine") && weapon_rounds(oo) + (int16_t)MEM16(oo + 0x22C) > 0) { s_switch_t = now; s_solo_swap = now + 60000; break; } }
            }
            if (s_solo && target && ((s_maus_in && now - s_maus_in < 1500) || (target->los == 1 && target->d < 25.0f && (bridge_rods(me) || hangar_done(me, now)))) && target->d > (s_maus_in ? 6.0f : 4.0f) && kind_has(mine, "flak_cannon")) {      /* rods while they are out there */
                int inh = strstr(tag_name(MEM32(w)), "flak_cannon") != NULL;
                if (inh ? weapon_rounds(w) + (int16_t)MEM16(w + 0x22C) > 0 : 1) {
                    if (!inh && now - s_switch_t > 1500) { s_switch_t = now; bot_log("[BOT] weapons: the fuel rod gun out, %.1f away\n", target->d); }
                    s_solo_swap = now + 1500; s_maus_rod = inh;
                }
            }
            if (s_solo && s_oth_wk >= 0 && s_cur_wk >= 0 && !in_vehicle && !(s_pick_want && s_pick_idx != NONE_IDX) && (now - s_deck_t < 1500 || now - s_aboard_t < 1500)) {      /* the Scarab: the rifle from the platform, the shotgun aboard (a minute of shotgun at 9 away: none of six, 2026-12-28) */
                int up = now - s_deck_t < 1500 && !(target && target->d < 4.0f) && !(s_wk[s_cur_wk].band == 2 && weapon_rounds(w) + (int16_t)MEM16(w + 0x22C) <= 0), so = !strcmp(s_wk[s_oth_wk].key, "shotgun"), sc = !strcmp(s_wk[s_cur_wk].key, "shotgun");
                if ((so && s_wk[s_cur_wk].band == 2) || (sc && s_wk[s_oth_wk].band == 2)) {
                    uint32_t oo = NONE_IDX; int k;
                    for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4); if (o != NONE_IDX && o != widx) { oo = object_ptr(o); break; } }
                    if (oo && oo != NONE_IDX && weapon_rounds(oo) + (int16_t)MEM16(oo + 0x22C) > 0) {
                        if ((up ? sc : so) && now - s_switch_t > 1200) { s_switch_t = now; bot_log("[BOT] weapons: the %s: %s\n", wk_name(s_oth_wk), up ? "from the platform" : "aboard"); }
                        s_solo_swap = now + 1200;
                    }
                }
            }
            if (s_solo && now - s_deck_t < 1500 && s_pick_want && s_pick_idx != NONE_IDX && now - s_pick_t < 15000 && s_oth_wk >= 0) {      /* the shotgun there: the rockets are what goes for it, not the rifle (2026-12-28) */
                uint32_t po = object_ptr(s_pick_idx);
                if (po && strstr(tag_name(MEM32(po)), "shotgun")) {
                    if (BLASTS(s_oth_wk) && now - s_switch_t > 1200) s_switch_t = now;
                    s_solo_swap = now + 1200;
                }
            }
            if (s_solo && now - s_deck_t < 1500 && !(s_pick_want && s_pick_idx != NONE_IDX) && strstr(tag_name(MEM32(w)), "rocket_launcher")) {      /* over the Scarab's deck: a grate he sees through but no rocket passes: his own killed him 14 times (2026-12-28) */
                int k, some = 0;
                for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4), oo; if (o != NONE_IDX && o != widx && (oo = object_ptr(o)) && weapon_rounds(oo) + (int16_t)MEM16(oo + 0x22C) > 0) some = 1; }
                if (some && now - s_switch_t > 1200) { s_switch_t = now; bot_log("[BOT] weapons: the rocket launcher away: a grate under him\n"); }
                if (some) s_solo_swap = now + 1200;
            } else if (s_solo && now - s_deck_t < 1500 && s_oth_wk >= 0 && BLASTS(s_oth_wk) && weapon_rounds(w) + (int16_t)MEM16(w + 0x22C) > 0) s_solo_swap = now + 1200;
            if (s_solo && target && now - s_switch_t > 1500 && now >= s_solo_swap) {      /* the sword: out when an Elite is near, away when they are all far */
                int k, have = 0, inhand = sword_in(w), ek = enemy_kind(target->obj);
                for (k = 0; k < 4; k++) {
                    uint32_t o = MEM32(mine + 0x218 + k * 4), oo;
                    if (o == NONE_IDX || o == widx || !(oo = object_ptr(o))) continue;
                    if (inhand ? weapon_rounds(oo) > 0 : sword_in(oo)) have = 1;
                }
                int bg = s_blade_go && now - s_blade_go < 1500;
                if (have && (inhand ? !bg && (target->d > (ek == EK_FLOOD ? 10.0f : 7.0f) || flood_bomb(target->obj) || ek == EK_DRONE || ek == EK_SENTINEL)
                                    : target->d < (ek == EK_FLOOD ? 6.5f : bg ? 9.0f : 3.2f) && !flood_bomb(target->obj) && target->los == 1 && fabsf(target->at.z - me.z) < (ek == EK_FLOOD || bg ? 2.0f : 1.2f) && ek != EK_HUNTER && ek != EK_DRONE && ek != EK_SENTINEL && ek != EK_GRUNT)) {
                    s_switch_t = now;
                    bot_log("[BOT] sword: %s (%.1f away)\n", inhand ? "away" : "out", target->d);
                }
            }
            if (s_solo && target && enemy_kind(target->obj) == EK_HUNTER && !sword_in(w)) {      /* a Hunter: whatever goes deep, at any range */
                if (s_cur_wk >= 0 && s_oth_wk >= 0 && now - s_switch_t > 1200 && now >= s_solo_swap && hunter_rank(s_oth_wk) > hunter_rank(s_cur_wk)) {
                    int k, ready = 0;
                    for (k = 0; k < 4; k++) { uint32_t o = MEM32(mine + 0x218 + k * 4); if (o != NONE_IDX && o != widx && object_ptr(o) && weapon_rounds(object_ptr(o)) > 0) ready = 1; }
                    if (ready) { s_switch_t = now; bot_log("[BOT] weapons: the %s for the Hunter (not the %s)\n", s_wk[s_oth_wk].key, s_wk[s_cur_wk].key); }
                }
            } else if (DMK && !(s_solo && sword_in(w)) && target && s_cur_wk >= 0 && s_oth_wk >= 0 && !(s_solo && hunter_rank(s_oth_wk) < hunter_rank(s_cur_wk) && kind_near(en, n_en, EK_HUNTER, 9.0f)) && now - s_switch_t > (s_solo && target->d < 4.5f ? 1200u : 5000u) && now >= s_solo_swap) {
                /* deathmatch: two weapons: the one that suits the range (its own record with it not too poor) */
                int k, tb = target->d < (s_solo && enemy_kind(target->obj) == EK_FLOOD ? 11.0f : 7.0f) ? 0 : target->d < 20.0f ? 1 : 2, ready = 0;
                int dc = s_wk[s_cur_wk].band - tb, dn = s_wk[s_oth_wk].band - tb;
                if (dc < 0) dc = -dc;
                if (dn < 0) dn = -dn;
                for (k = 0; k < 4; k++) {
                    uint32_t o = MEM32(mine + 0x218 + k * 4);
                    if (o != NONE_IDX && o != widx && object_ptr(o) &&
                        weapon_rounds(object_ptr(o)) > 0) ready = 1;
                }
                int fly = s_solo && ((target->d < 9.0f && enemy_kind(target->obj) == EK_DRONE) || (target->d < 11.0f && enemy_kind(target->obj) == EK_FLOOD && s_wk[s_cur_wk].power < 0.36f && s_wk[s_oth_wk].power < 0.36f));
                int blast = s_solo && target->d < 4.5f, nigh = s_solo && target->d < 6.0f;
                if (s_solo ? ready && !(blast && BLASTS(s_oth_wk)) && solo_pow(s_oth_wk, target->obj) - 0.3f * (nigh && SNIPES(s_oth_wk)) + 0.3f * (nigh && SNIPES(s_cur_wk)) + (blast && BLASTS(s_cur_wk)) - 0.12f * dn + (fly && SPRAYS(s_oth_wk)) > solo_pow(s_cur_wk, target->obj) - 0.12f * dc + 0.04f + (fly && SPRAYS(s_cur_wk))     /* the stronger one at this range */
                           : ready && dn + 1 <= dc && s_wk_deaths[s_oth_wk] <= s_wk_kills[s_oth_wk] + 3) {
                    s_switch_t = now;
                    bot_log("[BOT] weapons: switching to the %s for %s range (%.0f away; the %s is a %s-range weapon)\n",
                            wk_name(s_oth_wk), tb == 0 ? "close" : tb == 1 ? "middle" : "long", target->d,
                            wk_name(s_cur_wk), s_wk[s_cur_wk].band == 0 ? "close" : s_wk[s_cur_wk].band == 1 ? "middle" : "long");
                }
            }
            if (now - s_reload_t < 120) s_out_analog |= 4;     /* X tap: reload */
            if (s_solo && now - s_key_t < 300 && !sword_in(w) && sword_has(mine) && now - s_switch_t > 1200) {      /* on the Key they come to it: the sword in time */
                for (i = 0; i < n_en; i++) if (en[i].d < 6.0f && fabsf(en[i].at.z - me.z) < 1.6f && !flood_bomb(en[i].obj)) { s_switch_t = now; break; }
            }
            if (s_solo && now - s_cut_t < 250 && (now - s_cut_shoot < 250 ? sword_in(w) : !sword_in(w)) && now - s_switch_t > 1500) s_switch_t = now;      /* the gun or the sword for the cable */
            if (s_solo && now - s_cut_shoot < 250) s_out_analog = !sword_in(w) && fabsf(wrap(want_yaw - yaw)) < 0.06f && fabsf(want_pitch - pitch) < 0.06f && now % 260 < 130 ? (uint8_t)(s_out_analog | 0x80) : (uint8_t)(s_out_analog & ~0x80);
            if (now - s_switch_t < 120) s_out_analog |= 8;     /* Y tap: switch weapon */
        }
    }
    { uint32_t wi, ww = in_vehicle ? 0 : current_weapon(mine, &wi); s_status_rounds = ww ? weapon_rounds(ww) : -1; }
    /* B: held like every other button. One step of it (16 ms) the game mostly never read: 27 of 100 melees hit (2026-12-25) */
    if (s_solo && in_vehicle && vehicle != NONE_IDX && s_ng_tank == 2) {      /* where a Wraith's shell really goes, against the look: learned */
        uint32_t size, hw, data; static uint16_t seen[8]; static int sn; int j;
        if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, o = MEM16(e) && MEM8(e + 3) == 5 ? MEM32(e + 8) : 0; V3 v, a; const char *n;
            if (!o || dist3d(a = v3_at(o + 0x64), me) > 6.0f || !(n = tag_name(MEM32(o))) || !strstr(n, "mortar")) continue;
            for (j = 0; j < 8; j++) if (seen[j] == MEM16(e)) break;
            if (j < 8) continue;
            seen[sn++ & 7] = MEM16(e); v = vel_at(o);
            { V3 cv = vel_at(object_ptr(vehicle)); float ux = v.x - cv.x, uy = v.y - cv.y, up = atan2f(v.z - cv.z, hypotf(ux, uy)) - pitch;      /* his own, just out: learn from it */
              if (dist2d(a, eye) < 0.8f && fabsf(wrap(atan2f(uy, ux) - yaw)) < 0.12f && up > -0.1f && up < 0.4f) s_shell_up += (up - s_shell_up) * 0.4f; }
        }
    }
    if ((s_newf || s_mp) && in_vehicle && vehicle != NONE_IDX && object_ptr(vehicle)) {      /* on top of an enemy's tank it only stood there and fired: B, B, B until its driver is dead, then in */
        const char *tn = tag_name(MEM32(object_ptr(vehicle)));
        static DWORD on_t, said, last_foe; int foe = 0;
        if (strstr(tn, "wraith") || strstr(tn, "scorpion")) {
            for (i = 0; i < n_en; i++) if (en[i].obj && MEM32(en[i].obj + 0x14) == vehicle) foe = 1;
            if (foe && (int16_t)MEM16(mine + 0x1FC) != 0) {
                if (now - last_foe > 2000) on_t = now;
                last_foe = now; s_out_analog &= (uint8_t)~0xC0u;
                if (!s_melee_press || now - s_melee_press > 800) s_melee_press = now;
                if (now - said > 5000) { said = now; bot_log("[BOT] boarded: beating the driver out (seat %d, %lu s)\n", (int16_t)MEM16(mine + 0x1FC), (unsigned long)((now - on_t) / 1000)); }
            } else if (now - last_foe < 4000 && (int16_t)MEM16(mine + 0x1FC) != 0 && now - last_foe > 300 && s_hood_idx == NONE_IDX) { s_hood_idx = vehicle; s_hood_t = now; s_exit_until = now + 900; if (s_mp) hold_x = 1; bot_log("[BOT] boarded: its driver is dead: getting off\n"); }
        }
    }
    if (s_melee_press && now - s_melee_press < 130) s_out_analog = s_lunge_t && s_melee_press - s_lunge_t < 50 ? (uint8_t)((s_out_analog | 0x80) & ~2) : (uint8_t)((s_out_analog | 2) & ~0x80);
    if (s_solo && !in_vehicle && BLASTS(s_cur_wk)) {      /* something solid right in front of the muzzle: its own rocket (Sacred Icon's hill, 2026-12-29: one Flood left, dead the moment it fired) */
        V3 e8 = v3(eye.x, eye.y, eye.z - 0.15f), t8 = v3(eye.x + cosf(yaw) * cosf(pitch) * 4.5f, eye.y + sinf(yaw) * cosf(pitch) * 4.5f, eye.z - 0.15f + sinf(pitch) * 4.5f);
        int r = rk_front(e8, t8, now);      /* asked all the time with such a gun in hand, so the answer is there when it is to fire */
        if (r <= 0 && (s_out_analog & 0x80)) { static DWORD said; s_out_analog &= ~0x80u; if (now - said > 3000) { said = now; if (!r) bot_log("[BOT] rocket held: something solid %.1f in front\n", s_rk_d); else bot_log("[BOT] rocket held: no answer yet on what is in front\n"); } }
    }
    if (s_newf && target && target->d < 4.0f && !in_vehicle && BLASTS(s_cur_wk)) s_out_analog &= ~0x80u; if (s_solo && now - s_deck_t < 1500 && !in_vehicle && BLASTS(s_cur_wk)) s_out_analog &= ~0x80u;
    if (s_solo && target && target->d > 9.0f && me.x > 406.0f && me.x < 414.5f && me.y < -167.0f && me.y > -177.0f && now - s_maus_hunt > 300 && strstr(s_mem_map, "07a_")) s_out_analog &= ~0xC0u;      /* behind its entrance's corner likewise */
    if (s_solo && target && target->d > 6.5f && me.x > 415.0f && me.x < 430.0f && me.y < -179.0f && me.z < -8.6f && strstr(s_mem_map, "07a_")) s_out_analog &= ~0xC0u;      /* in the Mausoleum's tunnel: the two sides out there kill each other; rounds for those that come in */
    if (s_solo && in_vehicle && s_fly_on == 1 && fly_stay()) s_out_analog &= (uint8_t)~0x80u;      /* no shooting on the way */
    if (s_boost_t && (int)(s_boost_t - now) > 0 && in_vehicle && vehicle != NONE_IDX && object_ptr(vehicle) && (strstr(tag_name(MEM32(object_ptr(vehicle))), "ghost") || (s_fly_on == 1 && is_flyer(object_ptr(vehicle))))) {
        static DWORD said;
        s_out_analog |= 0x40;
        if (now - said > 5000) { said = now; bot_log("[BOT] driving: boost\n"); }
    }
    if (s_coax_t && (int)(s_coax_t - now) > 0 && in_vehicle) s_out_analog |= 0x40;
    if (s_mp && !in_vehicle && s_drive_idx == NONE_IDX && s_flip_idx == NONE_IDX && SET(S_VEH) != 0) {      /* an enemy's Ghost comes straight at it: up and aboard as it arrives (the campaign bot was run over again and again until it did) */
        static DWORD snatch_t; int gi; uint32_t go = 0; float gd = 3.6f;
        for (gi = 0; gi < n_en; gi++) {
            uint32_t v = en[gi].obj ? MEM32(en[gi].obj + 0x14) : NONE_IDX, vo; float d;
            if (v == NONE_IDX || !(vo = object_ptr(v)) || !strstr(tag_name(MEM32(vo)), "ghost")) continue;
            d = dist3d(v3_at(vo + 0x64), me); if (d < gd) { gd = d; go = vo; }
        }
        if (go) {
            V3 gp = v3_at(go + 0x64), v = vel_at(go); float cl = ((me.x - gp.x) * v.x + (me.y - gp.y) * v.y) / (gd > 0.1f ? gd : 0.1f);
            if (cl > 0.05f && now - snatch_t > 1800) { snatch_t = now; s_jump_until = now + 150; bot_log("[BOT] hijack: a Ghost comes at me (%.1f away): up and aboard\n", gd); }
        }
        if (now - snatch_t < 1200) hold_x = 1;
    }
    if (hold_x) s_out_analog |= 4;                          /* X held: get in / out of a vehicle */
    if (s_solo && !in_vehicle && strstr(tag_name(MEM32(mine)), "dervish")) {      /* the Arbiter's camouflage: to get away, and on a run */
        static DWORD camo_t, camo_p;
        int li, ahead = 0, at_it = 0;      /* on a run: kept for the place ahead that keeps killing him (2026-12-26 Quarantine Zone: spent at the start, dead in the doorway) */
        if (s_push_t && s_fly_k < 0) for (li = 0; li < 8; li++) if (s_lesson[li].n >= 3 && dist3d(s_lesson[li].at, s_push_at) < dist3d(me, s_push_at) - 1.0f) { if (dist3d(s_lesson[li].at, me) < 7.0f) at_it = 1; else ahead = 1; }
        { static DWORD cl; if (cl != s_life_t) { cl = s_life_t; camo_t = 0; } }      /* a new life has it full again */
        s_camo_last = camo_t;
        if (DRY_RUN) {      /* it lasts some 5 s: not from the start, where they are behind him, but past those ahead; and again as soon as it has filled up */
            if (now - s_dry_run > 2600 && (!camo_t || now - camo_t > 9500) && now - camo_p > 700) {
                if (!camo_t || now - camo_t > 16000) camo_t = s_camo_run = now;
                camo_p = now; bot_log("[BOT] camouflage on: %.1f s into the run\n", (now - s_dry_run) / 1000.0f);
            }
        } else if (s_walk_out && !s_retreat) { if (now - camo_t > 15000 && yard_wave(me)) { camo_t = camo_p = s_camo_run = now; bot_log("[BOT] camouflage on: past the last wave\n"); } }
        else if (now - camo_t > 15000 && s_rush_t && now - s_rush_t < 500) { camo_t = camo_p = s_camo_run = now; bot_log("[BOT] camouflage on: at one of them\n"); }
        else if (now - camo_t > 15000 && at_it) { camo_t = camo_p = s_camo_run = now; bot_log("[BOT] camouflage on: past the place that kills me\n"); }
        else if (!(ahead && !s_retreat) && now - camo_t > 15000 && n_en && now - s_life_t > 300 && ((s_retreat && MEMF(mine + 0xF0) < 0.4f) || (s_push_t && (!target || s_fly_k >= 0)) || (s_lesson_n >= 3 && n_en >= 3 && now - s_life_t < 2500 && !s_arm_first))) { camo_t = camo_p = now; if (now - s_life_t < 2500) s_camo_run = now; bot_log("[BOT] camouflage on\n"); }
        if (now - camo_p < 130) s_out_analog |= 0x20;       /* White */
        if (s_run_t && now - s_run_t < 300 && camo_t && now - camo_t < 5000) s_out_analog &= (uint8_t)~(0x80 | 0x40 | 2);      /* unseen as long as it does nothing */
        if (camo_t && now - camo_t < 4500 && (s_retreat || (now - s_camo_run < 4500 && !(target && target->d < (sword_has(mine) ? 3.0f : 1.8f))))) if (!(s_melee_press && now - s_melee_press < 130)) s_out_analog &= ~0x80;    /* a shot would end it */
    }
    if (s_solo && in_vehicle && is_throne(MEM32(mine + 0x14))) {
        static DWORD said, on0; static uint32_t foe; int q;
        if (now - said > 3000) on0 = now;
        for (foe = 0, q = 0; q < n_en; q++) if (MEM32(en[q].obj + 0x14) == MEM32(mine + 0x14)) foe = en[q].obj;
        if (now - said > 1000) { said = now; bot_log("[BOT] throne: on it %.1f s, punching, his body %.2f shields %.2f\n", (now - on0) * 0.001f, foe ? MEMF(foe + 0xEC) : -1.0f, foe ? MEMF(foe + 0xF0) : -1.0f); }
        s_out_analog = now % 400 < 130 ? 2 : 0;
    }
    /* carrying the flag, ball or bomb: it reads as an empty weapon, and the reload (X) or switch (Y) taps dropped it
     * 0.3 s after each pick-up; a grenade (left trigger) drops it too (2026-12-19 assault tests) */
    if (s_ob_carry) s_out_analog &= ~(4u | 8u | 0x40u | 0x80u);   /* 2026-12-20: and the trigger (held before every drop) */
    /* about to pick it up (the scan sees a pick-up up to 0.3 s late): no X, Y or grenade either */
    if (s_ob_x && now - s_ob_x < 1500) s_out_analog &= ~(8u | 0x40u);
    {   /* 2026-12-20: what was pressed before a drop */
        s_btn_ring[s_btn_ri & 127].t = now; s_btn_ring[s_btn_ri & 127].a = s_out_analog; s_btn_ring[s_btn_ri & 127].d = s_out_buttons; s_btn_ri++;
    }
    s_have_out = 1;

    if (now - s_last_status > 5000) {
        s_last_status = now;
        if (s_leading) bot_log("[BOT] solo: leading, point %d of %d, the other player idle %.0f s\n", s_lead_i, s_prog_n, (now - s_idle_t) / 1000.0f);
        bot_log("[BOT] %s%s%s: me %.1f %.1f %.1f%s, leader %.1f away%s, trail %d, enemies %d (target %s, hidden %s), aim err "
                "yaw %.2f pitch %.2f, shields %.2f%s, rounds %d (magazine %d), firing %d%%, %s\n",
                s_order_names[s_mode], s_mode == BOT_AUTO || mode != s_mode ? "/" : "", s_mode == BOT_AUTO || mode != s_mode ? (mode == BOT_AUTO ? "stand" : s_order_names[mode]) : "", me.x, me.y, me.z, in_vehicle ? " (in a vehicle)" : "", dl,
                lead_vehicle != NONE_IDX ? " (driving)" : "", s_trail_n, n_en, target ? "yes" : "no", hidden ? "yes" : "no",
                yerr, perr, MEMF(mine + 0xF0), s_retreat ? ", in cover" : "", s_status_rounds, s_wpn_max,
                s_fire_chances ? s_fire_ticks * 100 / s_fire_chances : 0, moving == 2 ? "side-stepping" : moving ? "walking" : "standing");
        s_fire_chances = s_fire_ticks = 0;
    }
}

/* usb_gamepad.c report filter: pad 0's report, after the host pad and the pad file */
static void bot_filter(int pad, uint8_t *out)
{
    DWORD now = GetTickCount();
    int j;
    if (pad != BOT_PAD) return;
    if (now - s_last_cmd_check > 1000) { s_last_cmd_check = now; read_order(); }
    if (s_mode <= BOT_OFF) return;
    if (now - s_last_step >= 15) { s_last_step = now; bot_step(now); }
    if (!s_have_out) return;
    for (j = 0; j < 4; j++) {
        int16_t cur;
        memcpy(&cur, &out[12 + j * 2], 2);
        /* a real stick or the pad file wins, past a dead zone: 2026-12-05 a test PC's controller rests a little off
         * centre and kept the bot from ever walking or turning */
        if (cur > -7000 && cur < 7000) memcpy(&out[12 + j * 2], &s_out_stick[j], 2);
    }
    out[2] |= s_out_buttons;
    for (j = 0; j < 8; j++)
        if (s_out_analog & (1u << j)) out[4 + j] = 0xFF;
}

/* ---- orders from the keyboard, between PCs (pad 0's bot only) ---- */
#if BOT_PAD == 0

/* ---- adding bots in split screen: F3 adds one, Shift+F3 takes the last one out (the user, 2026-12-07: "how can
 * i enter bots in the game on my own"). Only on the four-quadrant Choose Profile screen (System Link or Split
 * Screen, after player 1 has picked a profile). The next pad (2, 3, 4) presses A, Down, A: its profile list opens on
 * Create New Profile, and the bot profiles (folders 0000B07xxxxx, made here from a copy of an existing profile, with
 * a Halo name) sort first, so Down is always a bot profile, never a person's. Then data\bot<N>.txt is written
 * ("lead": on its own, other players are the enemies in a free-for-all). ---- */
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
extern volatile LONG g_h2_profile_screen;     /* h2_diag.c */
#define BOT_PROFILES 3
#define BOT_PROFILE_PREFIX "0000B07"
typedef struct { uint8_t dig, ana; DWORD from, to; } PadPress;
static PadPress s_press[4][6];
static volatile LONG s_press_n[4];

/* added by the add-bot steps, read by the input thread: one lock, finished presses dropped one by one (clearing the
 * whole list could wipe a press added at that moment), held 120 ms so a slow frame does not miss it (2026-12-07) */
static SRWLOCK s_press_lock = SRWLOCK_INIT;
static void press_add(int pad, uint8_t dig, uint8_t ana, DWORD at)
{
    DWORD now = GetTickCount();
    LONG i, n = 0;
    AcquireSRWLockExclusive(&s_press_lock);
    for (i = 0; i < s_press_n[pad]; i++)
        if ((LONG)(now - s_press[pad][i].to) < 0) s_press[pad][n++] = s_press[pad][i];
    if (n < 6) { s_press[pad][n].dig = dig; s_press[pad][n].ana = ana; s_press[pad][n].from = at; s_press[pad][n].to = at + 120; n++; }
    s_press_n[pad] = n;
    ReleaseSRWLockExclusive(&s_press_lock);
}
static void press_apply(int pad, uint8_t *out)
{
    DWORD now = GetTickCount();
    LONG i;
    AcquireSRWLockShared(&s_press_lock);
    for (i = 0; i < s_press_n[pad]; i++) {
        PadPress *p = &s_press[pad][i];
        if ((LONG)(now - p->from) >= 0 && (LONG)(now - p->to) < 0) {
            int j;
            out[2] |= p->dig;
            for (j = 0; j < 8; j++) if (p->ana & (1u << j)) out[4 + j] = 0xFF;
        }
    }
    ReleaseSRWLockShared(&s_press_lock);
}

static int hmac_sha1_zero_key(const uint8_t *data, ULONG n, uint8_t out[20])
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    UCHAR key[16] = { 0 };
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) return 0;
    if (BCryptCreateHash(a, &h, NULL, 0, key, sizeof key, 0) == 0) {
        ok = BCryptHashData(h, (PUCHAR)data, n, 0) == 0 && BCryptFinishHash(h, out, 20, 0) == 0;
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}

/* the bot profiles in data\UDATA\4d530064: made from a copy of the first other saved profile (its 500-byte
 * "profile": name at +8, 16 UTF-16 characters; signature = HMAC-SHA1 with a zero key over the first 0x1E0 bytes,
 * in the last 20), its SaveMeta.xbx naming it and its auxilary.bin. Returns how many there are. */
static char s_botname[BOT_PROFILES][17];
static int s_botname_n, s_bot_profiles_at_start = -1;
/* a profile file's name (16 UTF-16 characters at +8) in ASCII; "" if it cannot be read */
static void bot_profile_file_name(const char *p, char out[17])
{
    FILE *f;
    int k;
    out[0] = out[16] = 0;
    if (!(f = fopen(p, "rb"))) return;
    {
        uint16_t w[16];
        if (fseek(f, 8, SEEK_SET) == 0 && fread(w, 2, 16, f) == 16)
            for (k = 0; k < 16; k++) { out[k] = (char)w[k]; if (!w[k]) break; }
    }
    fclose(f);
}
static int bot_name_in(char (*list)[17], int n, const char *nm)
{
    while (n-- > 0) if (!_stricmp(list[n], nm)) return 1;
    return 0;
}
static int bot_profiles_ensure(void)
{
    const char *const *names = s_bot_builtin;
    char dir[MAX_PATH], pat[MAX_PATH], tmpl[MAX_PATH] = "", used[BOT_PROFILES][17], other[4][17];
    WIN32_FIND_DATAA fd;
    HANDLE fh;
    int have = 0, made = 0, others = 0, k;
    uint8_t prof[500];
    FILE *f;
    {   /* the dedicated server keeps its bots with its own profile in data\ServerData (h2_server.c), out of the
         * normal game's profile list */
        extern int h2_server_on(void);
        extern void h2_server_save_root(char *out, size_t n);
        if (h2_server_on()) {
            h2_server_save_root(dir, sizeof dir);
            strncat(dir, "\\UDATA\\4d530064", sizeof dir - strlen(dir) - 1);
        } else bot_path(dir, sizeof dir, "UDATA\\4d530064");
    }
    snprintf(pat, sizeof pat, "%s\\*", dir);
    if ((fh = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
        if (!strncmp(fd.cFileName, BOT_PROFILE_PREFIX, 7)) {
            char p[MAX_PATH];
            if (have < BOT_PROFILES) {
                snprintf(p, sizeof p, "%s\\%s\\profile", dir, fd.cFileName);
                bot_profile_file_name(p, used[have]);
            }
            have++;
        } else {   /* another profile (the player's, or the dedicated server's own): the template, and a name no bot gets */
            char p[MAX_PATH];
            snprintf(p, sizeof p, "%s\\%s\\profile", dir, fd.cFileName);
            if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) continue;
            if (!tmpl[0]) snprintf(tmpl, sizeof tmpl, "%s\\%s", dir, fd.cFileName);
            if (others < 4) { bot_profile_file_name(p, other[others]); if (other[others][0]) others++; }
        }
    } while (FindNextFileA(fh, &fd));
    FindClose(fh);
    if (!tmpl[0]) {   /* a fresh install (Docker / a test PC) has no player profile: data\profile-template (the image's) */
        char p[MAX_PATH];
        bot_path(p, sizeof p, "profile-template\\profile");
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) bot_path(tmpl, sizeof tmpl, "profile-template");
    }
    for (k = 0; k < have && k < BOT_PROFILES; k++) snprintf(s_botname[k], 17, "%s", used[k]);
    s_botname_n = have < BOT_PROFILES ? have : BOT_PROFILES;
    if (have >= BOT_PROFILES) return have;
    if (!tmpl[0]) { bot_log("[BOT] add bot: no saved profile to copy for the bot profiles (make one profile first)\n"); return have; }
    {
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\profile", tmpl);
        if (!(f = fopen(p, "rb"))) return have;
        k = (int)fread(prof, 1, sizeof prof, f);
        fclose(f);
        if (k != (int)sizeof prof) { bot_log("[BOT] add bot: %s is not a 500-byte profile\n", p); return have; }
    }
    srand(GetTickCount());
    for (k = 1; have < BOT_PROFILES && k < 100; k++) {
        char fold[MAX_PATH], p[MAX_PATH], q[MAX_PATH];
        const char *nm = NULL;
        uint8_t pr[500], sig[20];
        int tries, i, j;
        snprintf(fold, sizeof fold, "%s\\" BOT_PROFILE_PREFIX "%05d", dir, k);
        if (GetFileAttributesA(fold) != INVALID_FILE_ATTRIBUTES) continue;
        {   /* data\bot_names.txt (optional): one name per line, used in order before the built-in list */
            static char mine[16][17];
            static int mine_n = -1;
            if (mine_n < 0) {
                char np[MAX_PATH], line[128];
                FILE *nf;
                mine_n = 0;
                bot_path(np, sizeof np, "bot_names.txt");
                if ((nf = fopen(np, "r")) != NULL) {
                    while (mine_n < 16 && fgets(line, sizeof line, nf)) {
                        char *s = line, *e;
                        while (*s == ' ' || *s == '\t') s++;
                        for (e = s + strlen(s); e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'); e--) ;
                        *e = 0;
                        if (*s) snprintf(mine[mine_n++], 17, "%s", s);
                    }
                    fclose(nf);
                }
            }
            for (tries = 0; tries < mine_n && !nm; tries++) {
                for (i = 0; i < have && i < BOT_PROFILES; i++) if (!strcmp(used[i], mine[tries])) break;
                if ((i == have || i == BOT_PROFILES) && !bot_name_in(other, others, mine[tries])) nm = mine[tries];
            }
        }
        for (tries = 0; tries < 50 && !nm; tries++) {
            const char *c = names[rand() % BOT_BUILTIN_N];
            for (i = 0; i < have && i < BOT_PROFILES; i++) if (!strcmp(used[i], c)) break;
            if ((i == have || i == BOT_PROFILES) && !bot_name_in(other, others, c)) nm = c;
        }
        if (!nm) nm = "Spartan Bot";
        memcpy(pr, prof, sizeof pr);
        memset(pr + 8, 0, 32);
        for (j = 0; nm[j] && j < 16; j++) { pr[8 + j * 2] = (uint8_t)nm[j]; pr[9 + j * 2] = 0; }
        if (!hmac_sha1_zero_key(pr, 0x1E0, sig)) { bot_log("[BOT] add bot: could not sign a profile\n"); return have; }
        memcpy(pr + 0x1E0, sig, 20);
        if (!CreateDirectoryA(fold, NULL)) continue;
        snprintf(p, sizeof p, "%s\\profile", fold);
        if ((f = fopen(p, "wb")) != NULL) { fwrite(pr, 1, sizeof pr, f); fclose(f); }
        snprintf(p, sizeof p, "%s\\SaveMeta.xbx", fold);
        if ((f = fopen(p, "wb")) != NULL) {
            char meta[64];
            int len = snprintf(meta, sizeof meta, "Name=Profile: %s\r\n", nm);
            fputc(0xFF, f); fputc(0xFE, f);
            for (j = 0; j < len; j++) { fputc(meta[j], f); fputc(0, f); }
            fclose(f);
        }
        snprintf(p, sizeof p, "%s\\auxilary.bin", tmpl);
        snprintf(q, sizeof q, "%s\\auxilary.bin", fold);
        CopyFileA(p, q, TRUE);
        if (have < BOT_PROFILES) { snprintf(used[have], 17, "%s", nm); snprintf(s_botname[have], 17, "%s", nm); s_botname_n = have + 1; }
        have++; made++;
        bot_log("[BOT] add bot: made the bot profile \"%s\" (%s)\n", nm, fold);
    }
    (void)made;
    return have;
}

/* how many of the signed-in local players carry a bot profile's name (searched as UTF-16 in their 0x44-byte
 * entries after the count at 0x56B000) */
static int bots_signed_in(void)
{
    int e, b, n = 0;
    for (e = 0; e < 4; e++) {
        uint32_t base = 0x56B004u + (uint32_t)e * 0x44u;
        for (b = 0; b < s_botname_n; b++) {
            int len = (int)strlen(s_botname[b]), off, j, hit = 0;
            if (!len) continue;
            for (off = 0; off + len * 2 <= 0x44 && !hit; off += 2) {
                for (j = 0; j < len; j++) if (MEM16(base + off + j * 2) != (uint16_t)(uint8_t)s_botname[b][j]) break;
                if (j == len && MEM16(base + off + len * 2) == 0) hit = 1;
            }
            if (hit) { n++; break; }
        }
    }
    return n;
}
/* h2_coop.c: player builds keep bots out of campaign co-op (user, 2026-12-09: co-op bots are for our own testing) */
/* counted from each pad's bot being on (bot.txt / botN.txt): the signed-in names at 0x56B000 are only kept while
 * the four boxes are up (2026-12-09 a test PC: 0 in the co-op lobby with a bot as player 2) */
int h2_bot_on_pad1(void);
int h2_bot_on_pad2(void);
int h2_bot_on_pad3(void);
int h2_bot_local_bots(void) { return (s_mode > BOT_OFF) + h2_bot_on_pad1() + h2_bot_on_pad2() + h2_bot_on_pad3(); }
static void local_dump(void)
{
    char line[400];
    int e, k, n;
    for (e = 0; e < 4; e++) {
        uint32_t base = 0x56B004u + (uint32_t)e * 0x44u;
        n = snprintf(line, sizeof line, "[BOT] add bot: local player entry %d:", e);
        for (k = 0; k < 0x44 && n < (int)sizeof line - 4; k++) n += snprintf(line + n, sizeof line - n, " %02X", MEM8(base + k));
        bot_log("%s\n", line);
    }
    {   /* where the game keeps the signed-in names: every place the bot names and "Captain" sit as UTF-16 */
        static const char *extra = "Captain";
        int b;
        for (b = 0; b <= s_botname_n; b++) {
            const char *nm = b < s_botname_n ? s_botname[b] : extra;
            int len = (int)strlen(nm), hits = 0, j;
            uint32_t a;
            char out[300];
            int o = snprintf(out, sizeof out, "[BOT] add bot: \"%s\" at", nm);
            for (a = 0x10000; a < 0x3FF0000 && hits < 12; a += 2) {
                if (MEM16(a) != (uint16_t)(uint8_t)nm[0]) continue;
                for (j = 1; j < len; j++) if (MEM16(a + j * 2) != (uint16_t)(uint8_t)nm[j]) break;
                if (j == len && MEM16(a + len * 2) == 0) { o += snprintf(out + o, sizeof out - o, " %06X", a); hits++; }
            }
            bot_log("%s\n", out);
        }
    }
}

static DWORD s_add_check_t;
static int s_add_bots;          /* when to look whether the add (or the removal) took */
static int s_add_pad = -1, s_add_count, s_add_remove, s_add_stage, s_add_downs;
static LONG s_add_seq;
static int s_add_queue;         /* adds asked for while one was busy (the server asks for the next as soon as one joins) */
static int s_add_target;        /* "add N" from data\addbot.txt: the bots wanted in all (0: no limit) */
static DWORD s_add_queue_t;
static int s_add_lobby;         /* "lobbyadd": the dedicated server's lobby, not the four boxes (a pad's A there opens its
                                 * profile list and the bot joins the lobby straight away, 2026-12-08 a test PC) */
extern volatile LONG g_h2_screen_id, g_h2_screen_seq;   /* h2_diag.c */
/* Choose Profile's Y (add) / X (remove) for player 1 (bot_filter_all, 2026-12-09): asked here, done on the bot
 * thread. s_add_tell: this add came from the pad, so its outcome is shown on screen (halo2_overlay_notice),
 * not only in the bot log; s_add_notify keeps that for the whole join. */
static volatile LONG s_pad_add_req;
/* the four boxes on top (no profile list, "Sign out?" box or name keyboard over them): the Y/X prompt
 * (overlay.c) and the Y/X catch go by it. The game reports screens only as they open, so the closing of a list
 * is inferred: a sign-in or sign-out, a person's A or B on a list or "Sign out?" box with no new screen after it,
 * or the end of a bot's join. Hidden rather than wrong when unsure (the name keyboard's own A and B). */
volatile LONG g_h2_boxes_top;                 /* overlay.c */
static volatile LONG s_ab_press;              /* a person's A or B (bot_filter_all) */
static int s_pad_add_off = -1;               /* the dedicated server: no Y/X (h2_bot_init) */
static void boxes_track(void)
{
    static LONG seq = -1, sub;
    static uint32_t cnt = 0xFFFFFFFFu;
    static DWORD armed;
    static int was_adding;
    DWORD now = GetTickCount();
    uint32_t c = MEM32(0x56B000);
    int adding = s_add_pad >= 0;
    if (s_pad_add_off) { g_h2_boxes_top = 0; return; }
    if (g_h2_screen_seq != seq) {
        seq = g_h2_screen_seq;
        armed = 0;
        sub = g_h2_screen_id;
        g_h2_boxes_top = sub == 30;
    }
    if (!g_h2_profile_screen) { g_h2_boxes_top = 0; cnt = c; was_adding = adding; return; }
    if (c != cnt) {
        if (cnt != 0xFFFFFFFFu && !g_h2_boxes_top) { g_h2_boxes_top = 1; sub = 30; armed = 0; }
        cnt = c;
    }
    if (InterlockedExchange(&s_ab_press, 0) && !g_h2_boxes_top && (sub == 10 || sub == 7)) armed = now + 700;
    if (armed && (LONG)(now - armed) >= 0) { armed = 0; g_h2_boxes_top = 1; sub = 30; }
    if (was_adding && !adding && !g_h2_boxes_top) { g_h2_boxes_top = 1; sub = 30; armed = 0; }
    was_adding = adding;
}
static int s_add_tell, s_add_notify;
void halo2_overlay_notice(const char *text, int ms);   /* overlay.c */
static void add_say(const char *text)
{
    if (s_add_tell || s_add_notify) halo2_overlay_notice(text, 3500);
}
/* the dedicated server (h2_server.c) waits for this before it adds or takes out the next bot */
int h2_bot_add_busy(void) { return s_add_pad >= 0 || s_add_queue > 0; }
/* the server gave up waiting (a bot found no bot profile in time): stop the add and drop its presses still to come,
 * so none of them lands in the lobby, where a pad's A can start a match (2026-12-08, Linux Docker test) */
void h2_bot_add_cancel(void)
{
    int p;
    if (s_add_pad >= 0 || s_add_queue > 0)
        bot_log("[BOT] add bot: the server stopped waiting: player %d's add cancelled, %d queued dropped\n", s_add_pad + 1, s_add_queue);
    s_add_pad = -1; s_add_queue = 0;
    AcquireSRWLockExclusive(&s_press_lock);
    for (p = 0; p < 4; p++) s_press_n[p] = 0;
    ReleaseSRWLockExclusive(&s_press_lock);
}
static void addbot_key(int remove)
{
    DWORD now = GetTickCount();
    uint32_t count = MEM32(0x56B000);
    LONG seq0 = g_h2_screen_seq;     /* before the press: on a slow disk the list opened while the file below was read */
    char p[MAX_PATH], nm[16];
    int pad;
    if (s_add_pad >= 0) {
        if (!remove && s_add_queue < 3) { s_add_queue++; bot_log("[BOT] add bot: busy with the last one: next in line\n"); add_say("Another bot is on its way"); }
        else { bot_log("[BOT] add bot: still busy with the last one\n"); add_say("One moment: a bot is still joining"); }
        return;
    }
    if (!g_h2_profile_screen && !s_add_lobby) {
        bot_log("[BOT] add bot: go to System Link or Split Screen and wait on the Choose Profile screen (four boxes) first\n");
        return;
    }
    if (count < 1 || count > 4) { bot_log("[BOT] add bot: pick player 1's profile first\n"); add_say("Pick your profile first, then add bots"); return; }
    if (remove) {
        pad = (int)count - 1;
        snprintf(nm, sizeof nm, "bot%d.txt", pad + 1);
        bot_path(p, sizeof p, nm);
        if (pad < 1 || GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) { bot_log("[BOT] add bot: the last player is not a bot\n"); add_say("No bot to remove"); return; }
        DeleteFileA(p);
        press_add(pad, 0, 0x02, now);                 /* B: "Sign out?" (on No); in a lobby B alone leaves it */
        if (!s_add_lobby) {
            press_add(pad, 0x01, 0, now + 1200);      /* Up: Sign Me Out */
            press_add(pad, 0, 0x01, now + 1800);      /* A */
        }
        bot_log("[BOT] add bot: taking player %d's bot out%s\n", pad + 1, s_add_lobby ? " of the lobby" : "");
        add_say("Removing the bot");
    } else {
        if (count >= 4) { bot_log("[BOT] add bot: all 4 places are taken\n"); add_say("All 4 places are taken"); return; }
        if (bot_profiles_ensure() < 1) { add_say("Bots need a profile of yours to copy: make one, then restart the game"); return; }
        if (s_bot_profiles_at_start < BOT_PROFILES) {
            /* the game reads the profile list once: ones made after it started are not in it, and Down would land
             * on a person's profile (2026-12-07 a test PC: player 2 got the owner's profile) */
            bot_log("[BOT] add bot: the bot profiles were just made: quit and start the game once so it lists them\n");
            add_say("The bots' profiles are ready: restart the game once to add bots");
            return;
        }
        pad = (int)count;                            /* players join in pad order: the next one */
        press_add(pad, 0, 0x01, now);                 /* A: join, the profile list opens (then Downs and A) */
        bot_log("[BOT] add bot: player %d joining with a bot profile\n", pad + 1);
        add_say("Adding a bot...");
    }
    if (s_add_tell) s_add_notify = 1;            /* from the pad: its queued ones too, until F3 or the file adds */
    s_add_pad = pad; s_add_count = (int)count; s_add_remove = remove; s_add_check_t = now + (remove ? 4000 : 6000);
    s_add_downs = 0;                                  /* first try: A on wherever its cursor starts */
    if (!remove) {
        /* the game remembers each controller's profile by name (data\Cache\preferences.dat, entries 0x40 apart from
         * 0x20, name UTF-16 at +0xC). Not a bot's (a new install, or the bot was renamed): the list starts on Create
         * New Profile, and one Down is the first free profile, the next bot's (2026-12-07 a test PC) */
        uint8_t pd[0x20 + 4 * 0x40];
        FILE *f;
        char was[20] = "";
        int b, i, known = 0;
        bot_path(p, sizeof p, "Cache\\preferences.dat");
        if ((f = fopen(p, "rb")) != NULL) {
            if (fread(pd, 1, sizeof pd, f) == sizeof pd)
                for (i = 0; i < 16; i++) {
                    uint8_t *c = pd + 0x20 + pad * 0x40 + 0xC + i * 2;
                    if (!c[0] && !c[1]) break;
                    was[i] = c[1] ? '?' : (char)c[0];
                    was[i + 1] = 0;
                }
            fclose(f);
        }
        for (b = 0; b < s_botname_n; b++) if (was[0] && !strcmp(was, s_botname[b])) known = 1;
        if (!known) {
            s_add_downs = 1;
            bot_log("[BOT] add bot: player %d's controller remembers \"%s\", not a bot: Down first\n", pad + 1, was);
        }
    }
    s_add_stage = remove ? 2 : 1; s_add_seq = seq0;
    s_add_bots = bots_signed_in();
}
/* the name local player `e` signed in with: UTF-16 at 0x51DB4C + e * 0x40 (found 2026-12-07 a test PC from the add-bot
 * dumps: players 2-4 "Halo Jumper", "Covie Hunter", "Blue Leader" at 51DB8C, 51DBCC, 51DC0C). 1 if it is a bot's. */
static int local_is_bot(int e, char *out, int n)
{
    uint32_t a = 0x51DB4Cu + (uint32_t)e * 0x40u;
    int i, b;
    for (i = 0; i < 16 && i < n - 1; i++) {
        uint16_t c = MEM16(a + i * 2);
        if (!c) break;
        out[i] = c < 128 ? (char)c : '?';
    }
    out[i] = 0;
    for (b = 0; b < s_botname_n; b++) if (s_botname[b][0] && !strcmp(out, s_botname[b])) return 1;
    return 0;
}
/* a wrong profile out again. In a lobby B alone takes the player out (the A of the four-box sign-out after it joined
 * player 4 again, back on the same wrong profile: 2026-12-09, "Default"); on Choose Profile (four boxes) B asks
 * "Sign out?": Up to Sign Me Out, A. */
static int s_add_signout;
static void addbot_signout(int pad, DWORD now)
{
    press_add(pad, 0, 0x02, now);
    if (!s_add_lobby) {
        press_add(pad, 0x01, 0, now + 1200);
        press_add(pad, 0, 0x01, now + 1800);
    }
}
/* another try with one more Down: the game starts each controller's cursor on the profile it used last (or the first
 * free one), so where the bot profiles are differs. Tries Down 0..7 times. */
static void addbot_retry(DWORD at, const char *why)
{
    if (++s_add_downs > 7) {
        bot_log("[BOT] add bot: player %d: no bot profile found in 8 tries (%s): giving up\n", s_add_pad + 1, why);
        add_say("The bot could not join");
        s_add_pad = -1;
        return;
    }
    bot_log("[BOT] add bot: player %d: %s: trying again with %d Down(s)\n", s_add_pad + 1, why, s_add_downs);
    s_add_stage = 3; s_add_check_t = at;
}
static void addbot_poll(void)
{
    DWORD now = GetTickCount();
    uint32_t count;
    if (s_add_pad < 0) {
        /* the next one in line, a second after the last one finished */
        if (s_add_queue > 0 && (LONG)(now - s_add_queue_t) >= 0) {
            s_add_queue--;
            /* the server says how many bots it wants ("add 3"): an add asked for while one was on its name keyboard
             * (the game's count moves there) is dropped once that many are in */
            if (s_add_target && (int)MEM32(0x56B000) - 1 >= s_add_target) {
                bot_log("[BOT] add bot: %d bot(s) in, as asked: the next in line is not needed\n", s_add_target);
                s_add_queue = 0;
            } else addbot_key(0);
        }
        return;
    }
    if (s_add_stage == 3) {                           /* join again: its profile list opens */
        if ((LONG)(now - s_add_check_t) < 0) return;
        /* still signed in from the last try (the sign-out did not take): out first, or this A lands in its profile
         * list on the same wrong profile (2026-12-09: player 4 stayed "Default") */
        if (MEM32(0x56B000) > (uint32_t)s_add_count) {
            char nm2[20];
            local_is_bot(s_add_pad, nm2, sizeof nm2);
            if (++s_add_signout > 3) {
                bot_log("[BOT] add bot: player %d will not sign out (\"%s\"): giving up\n", s_add_pad + 1, nm2);
                s_add_signout = 0;
                s_add_pad = -1;
                return;
            }
            addbot_signout(s_add_pad, now);
            s_add_check_t = now + 3500;
            bot_log("[BOT] add bot: player %d is still in as \"%s\": signing out again\n", s_add_pad + 1, nm2);
            return;
        }
        s_add_signout = 0;
        s_add_seq = g_h2_screen_seq;
        press_add(s_add_pad, 0, 0x01, now);
        s_add_stage = 1; s_add_check_t = now + 6000;
        return;
    }
    if (s_add_stage == 1) {
        /* wait for its profile list (screen 10) to open, then Down s_add_downs times and A. Pressed on a timer the
         * Down sometimes came before the list took input (2026-12-07 a test PC): the first press waits 1.2 s */
        if (g_h2_screen_seq != s_add_seq && g_h2_screen_id == 10) {
            int k;
            DWORD t = now + 1200;
            for (k = 0; k < s_add_downs; k++, t += 700) press_add(s_add_pad, 0x02, 0, t);
            press_add(s_add_pad, 0, 0x01, t + 300);
            s_add_stage = 2; s_add_seq = g_h2_screen_seq; s_add_check_t = t + 3800;
            return;
        }
        if ((LONG)(now - s_add_check_t) < 0) return;
        bot_log("[BOT] add bot: player %d's profile list did not open\n", s_add_pad + 1);
        add_say("The bot could not join");
        {   /* never leave a non-bot profile in: it would play as "Default" or as a person */
            char nm2[20];
            if (MEM32(0x56B000) > (uint32_t)s_add_count && !local_is_bot(s_add_pad, nm2, sizeof nm2)) {
                addbot_signout(s_add_pad, now);
                bot_log("[BOT] add bot: player %d is signed in as \"%s\", not a bot: signing it out\n", s_add_pad + 1, nm2);
            }
        }
        s_add_pad = -1;
        return;
    }
    if (!s_add_remove && g_h2_screen_seq != s_add_seq && g_h2_screen_id == 167) {
        press_add(s_add_pad, 0, 0x02, now);           /* B out of the name keyboard, B out of the list */
        press_add(s_add_pad, 0, 0x02, now + 900);
        s_add_seq = g_h2_screen_seq;
        addbot_retry(now + 3000, "landed on Create New Profile");
        return;
    }
    if ((LONG)(now - s_add_check_t) < 0) return;
    count = MEM32(0x56B000);
    if (s_add_remove) {
        bot_log(count < (uint32_t)s_add_count ? "[BOT] add bot: player %d's bot is out\n"
                                              : "[BOT] add bot: player %d did not leave (press B on that box yourself)\n", s_add_pad + 1);
    } else if (count > (uint32_t)s_add_count) {
        char name[20], p[MAX_PATH], nm[16];
        FILE *f;
        if (!local_is_bot(s_add_pad, name, sizeof name)) {
            /* signed in with a person's profile (or the game's "Default"): straight back out */
            addbot_signout(s_add_pad, now);
            bot_log("[BOT] add bot: player %d got \"%s\", not a bot profile: signing it out\n", s_add_pad + 1, name);
            addbot_retry(now + 4500, "not a bot profile");
            return;
        }
        snprintf(nm, sizeof nm, "bot%d.txt", s_add_pad + 1);
        bot_path(p, sizeof p, nm);
        if ((f = fopen(p, "w")) != NULL) { fputs("lead\n", f); fclose(f); }
        bot_log("[BOT] add bot: player %d is a bot now: \"%s\" (%s)\n", s_add_pad + 1, name, nm);
        {
            char say[64];
            snprintf(say, sizeof say, "%s joined", name);
            add_say(say);
        }
        s_add_queue_t = now + 1000;
    } else {
        press_add(s_add_pad, 0, 0x02, now);           /* B: close its list if it is still open */
        addbot_retry(now + 3000, "did not sign in");
        return;
    }
    s_add_pad = -1;
}

static uint32_t s_net_id;
static void send_order(SOCKET s, int order)
{
    char msg[64], p[MAX_PATH], host[128] = "";
    struct sockaddr_in to;
    FILE *f;
    int n = snprintf(msg, sizeof msg, "H2BOT %08X %s", s_net_id, s_order_names[order]);
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(BOT_PORT);
    to.sin_addr.s_addr = INADDR_BROADCAST;
    bot_path(p, sizeof p, "bot_send.txt");
    if ((f = fopen(p, "r")) != NULL) {
        if (fscanf(f, "%127s", host) != 1) host[0] = 0;
        fclose(f);
    }
    if (host[0]) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
            to.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
        }
    }
    sendto(s, msg, n, 0, (struct sockaddr *)&to, sizeof to);
    bot_log("[BOT] key order sent: %s (to %s)\n", s_order_names[order], host[0] ? host : "broadcast");
}

static DWORD WINAPI bot_thread(LPVOID arg)
{
    WSADATA wsa;
    SOCKET s;
    struct sockaddr_in me;
    BOOL yes = TRUE;
    u_long nb = 1;
    static const int keys[5] = { VK_F5, VK_F6, VK_F7, VK_F12, VK_F10 };
    static const int key_orders[5] = { BOT_FOLLOW, BOT_HOLD, BOT_ATTACK, BOT_AUTO, BOT_REGROUP };
    int down[5] = { 0 }, k;
    (void)arg;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_port = htons(BOT_PORT); me.sin_addr.s_addr = INADDR_ANY;
    bind(s, (struct sockaddr *)&me, sizeof me);
    ioctlsocket(s, FIONBIO, &nb);
    for (;;) {
        char buf[128];
        int n;
        DWORD pid = 0;
        Sleep(30);
        /* keys, only with this game's window in front */
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        for (k = 0; k < 5; k++) {
            int d = pid == GetCurrentProcessId() && (GetAsyncKeyState(keys[k]) & 0x8000);
            if (d && !down[k]) {
                send_order(s, key_orders[k]);
                if (s_mode >= 0) set_order(key_orders[k], "key on this PC");
            }
            down[k] = d;
        }
        /* F3: add a bot in split screen, Shift+F3: take the last one out */
        {
            static int f3_down;
            int d = pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_F3) & 0x8000);
            static DWORD file_t;
            LONG req = InterlockedExchange(&s_pad_add_req, 0);
            boxes_track();
            if (d && !f3_down) { s_add_notify = 0; addbot_key((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0); }
            f3_down = d;
            if (req) {                               /* Y / X on Choose Profile (bot_filter_all) */
                s_add_tell = 1;
                addbot_key(req == 2);
                s_add_tell = 0;
            }
            if (GetTickCount() - file_t > 500) {     /* the same from data\addbot.txt ("add" or "remove"), then deleted */
                char ap[MAX_PATH], w[16] = "";
                FILE *af;
                file_t = GetTickCount();
                bot_path(ap, sizeof ap, "addbot.txt");
                if ((af = fopen(ap, "r")) != NULL) {
                    int tgt = 0;
                    char btn[16] = "";
                    if (fscanf(af, "%15s", w) != 1) w[0] = 0;
                    else if (!_stricmp(w, "press")) { if (fscanf(af, "%d %15s", &tgt, btn) != 2) tgt = 0; }
                    else if (fscanf(af, "%d", &tgt) == 1 && tgt >= 1 && tgt <= 3) s_add_target = tgt;
                    fclose(af);
                    DeleteFileA(ap);
                    if (!_stricmp(w, "press")) {
                        /* dev: "press <player 1-4> <a|b|x|y|start|back|up|down>" on that pad */
                        static const char *nm[10] = { "up", "down", "left", "right", "start", "back", "a", "b", "x", "y" };
                        int i;
                        for (i = 0; i < 10 && _stricmp(btn, nm[i]); i++) {}
                        if (tgt >= 1 && tgt <= 4 && i < 10) {
                            press_add(tgt - 1, i < 6 ? (uint8_t)(1u << i) : 0, i >= 6 ? (uint8_t)(1u << (i - 6)) : 0, GetTickCount());
                            bot_log("[BOT] dev: player %d presses %s (screen %ld, %u local)\n", tgt, btn, g_h2_screen_id, MEM32(0x56B000));
                        }
                    }
                    else if (!_stricmp(w, "dump")) { bot_profiles_ensure(); local_dump(); }
                    else {
                        /* "add N" / "remove" on the four boxes; "lobbyadd N" / "leave" in the server's lobby */
                        int lobby = !_stricmp(w, "lobbyadd") || !_stricmp(w, "leave");
                        if (s_add_pad < 0 && !s_add_queue) s_add_lobby = lobby;
                        s_add_notify = 0;
                        addbot_key(!_stricmp(w, "remove") || !_stricmp(w, "leave"));
                    }
                }
            }
            addbot_poll();
        }
        /* orders from another PC */
        while ((n = recv(s, buf, sizeof buf - 1, 0)) > 0) {
            char word[32] = "";
            unsigned id = 0;
            buf[n] = 0;
            if (sscanf(buf, "H2BOT %x %31s", &id, word) != 2 || id == s_net_id) continue;
            if (s_mode >= 0) {
                int o = order_from_word(word);
                if (o >= 0) set_order(o, "key on the other PC");
            }
        }
    }
}

extern void (*g_usb_gamepad_report_filter)(int pad, uint8_t *report);
extern void h2_bot2_init(void), h2_bot3_init(void), h2_bot4_init(void);
extern void h2_bot2_filter(int pad, uint8_t *out), h2_bot3_filter(int pad, uint8_t *out), h2_bot4_filter(int pad, uint8_t *out);

/* every pad's report goes to that pad's bot (each is idle without its dataot<N>.txt) */
static void bot_filter_all(int pad, uint8_t *out)
{
    /* Choose Profile (the four boxes, screen 30): player 1's Y adds a bot, X takes the last one out (the prompt
     * is drawn by overlay.c). The game never sees those two buttons there. Not on the dedicated server, whose
     * own bots come from its settings. */
    if (pad >= 0 && pad < 4 && !s_pad_add_off) {
        static int ab_was[4], y_was, x_was;
        int ab = out[4] > 0x80 || out[4 + 1] > 0x80;      /* a person's own A or B (bots' presses come after) */
        if (ab && !ab_was[pad] && g_h2_profile_screen) InterlockedExchange(&s_ab_press, 1);
        ab_was[pad] = ab;
        if (pad == 0) {
            int y = out[4 + 3] > 0x80, x = out[4 + 2] > 0x80;
            /* also while a bot joins (its own list is open): the press waits in line (a test PC 2026-12-09: a
             * second Y during a join was lost and went to the game) */
            if (g_h2_boxes_top || (s_add_pad >= 0 && g_h2_profile_screen)) {
                if (y && !y_was) InterlockedExchange(&s_pad_add_req, 1);
                if (x && !x_was) InterlockedExchange(&s_pad_add_req, 2);
                out[4 + 2] = out[4 + 3] = 0;
            }
            y_was = y; x_was = x;
        }
    }
    if (pad >= 0 && pad < 4 && s_press_n[pad]) press_apply(pad, out);
    switch (pad) {
    case 0: bot_filter(pad, out); break;
    case 1: h2_bot2_filter(pad, out); break;
    case 2: h2_bot3_filter(pad, out); break;
    case 3: h2_bot4_filter(pad, out); break;
    }
}

/* called once from the co-op setup in development builds */
void h2_bot_init(void)
{
    InitializeCriticalSection(&s_log_cs);
    InitializeCriticalSection(&s_los_cs);
    s_net_id = GetTickCount() ^ (GetCurrentProcessId() << 16);
    {   /* Choose Profile's Y/X (bot_filter_all): not on the dedicated server, whose bots come from its settings.
         * A normal start (no -bot) clears players 2-4's bot files left from the last time, so a person who joins
         * as player 2 is never taken over by an old bot (2026-12-09: bots on by default). */
        extern int h2_server_on(void);
        s_pad_add_off = h2_server_on();
        if (!bot_allowed()) {
            char p[MAX_PATH], nm[16];
            int k;
            for (k = 2; k <= 4; k++) {
                snprintf(nm, sizeof nm, "bot%d.txt", k);
                bot_path(p, sizeof p, nm);
                if (DeleteFileA(p)) bot_log("[BOT] add bot: %s from the last time cleared (add bots again with Y)\n", nm);
            }
        }
    }
    h2_bot2_init(); h2_bot3_init(); h2_bot4_init();
    s_bot_profiles_at_start = bot_profiles_ensure();   /* before the game reads its profile list */
    g_usb_gamepad_report_filter = bot_filter_all;
    CreateThread(NULL, 0, bot_thread, NULL, 0, NULL);
    CreateThread(NULL, 0, mem_recv_thread, NULL, 0, NULL);
}
#else
/* split screen: pad BOT_PAD's bot, set up and called by pad 0's */
#if BOT_PAD == 1
#define BOT_FN(x) h2_bot2_##x
#elif BOT_PAD == 2
#define BOT_FN(x) h2_bot3_##x
#elif BOT_PAD == 3
#define BOT_FN(x) h2_bot4_##x
#elif BOT_PAD == 4
#define BOT_FN(x) h2_bot5_##x
#elif BOT_PAD == 5
#define BOT_FN(x) h2_bot6_##x
#elif BOT_PAD == 6
#define BOT_FN(x) h2_bot7_##x
#else
#define BOT_FN(x) h2_bot8_##x
#endif
void BOT_FN(filter)(int pad, uint8_t *out) { bot_filter(pad, out); }
void BOT_FN(init)(void)
{
    InitializeCriticalSection(&s_log_cs);
    InitializeCriticalSection(&s_los_cs);
}
#endif

/* ---- bots in the background (2026-12-07, the user: "have a user play fullscreen deathmatch and the bots being
 * integrated into the game"): each pad's bot says whether it is on; pad 0's module decides whether player 1 plays
 * alone on the screen (patch 50 in analysis/apply-gen-patches.py) */
#if BOT_PAD == 0
int h2_bot_on_pad0(void)
#elif BOT_PAD == 1
int h2_bot_on_pad1(void)
#elif BOT_PAD == 2
int h2_bot_on_pad2(void)
#elif BOT_PAD == 3
int h2_bot_on_pad3(void)
#else
int BOT_FN(on_remote)(void)
#endif
{
    return s_mode > BOT_OFF;
}

#if BOT_PAD == 0
int h2_bot_on_pad1(void);
int h2_bot_on_pad2(void);
int h2_bot_on_pad3(void);

/* 1 when player 1 is a person (no bot on pad 0) with a player, and every other local player is a bot.
 * RECOMP_BOTS_SPLIT=1 keeps the split screen (to watch the bots). Said in the log when it changes. */
static int bots_hidden(void)
{
    static int keep = -1, last = -1;
    uint32_t g = MEM32(0x4F54F0);
    int u, n = 0, on = 0;
    static int bench = -1;      /* RECOMP_BOTS_HIDE_ALL=1 (benchmarks): a bot on pad 0 too; player 1's view stays full screen */
    if (keep < 0) { const char *e = getenv("RECOMP_BOTS_SPLIT"); keep = e && *e == '1'; }
    if (bench < 0) { const char *e = getenv("RECOMP_BOTS_HIDE_ALL"); bench = e && *e == '1'; }
    if (g && !keep && (bench || !h2_bot_on_pad0()) && MEM32(g + 0xC) != NONE_IDX) {
        on = 1;
        for (u = 1; u < 4; u++) {
            int bot = u == 1 ? h2_bot_on_pad1() : u == 2 ? h2_bot_on_pad2() : h2_bot_on_pad3();
            if (MEM32(g + 0xC + u * 4) == NONE_IDX) continue;
            if (!bot) { on = 0; break; }
            n++;
        }
        if (!n) on = 0;
    }
    if (on != last) {
        last = on;
        bot_log("[BOT] screen: %s\n", on ? "player 1 plays full screen, the bots' views are not drawn"
                                         : "every local player has a view (split screen as the game sets it)");
    }
    return on;
}

/* the flag the game hooks in h2_interp.c read (patch 50): set every game tick */
extern volatile int g_h2_bots_hidden;
void h2_bots_hidden_update(void) { g_h2_bots_hidden = bots_hidden(); }
#endif
