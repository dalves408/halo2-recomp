/* h2_aim_assist.c -- no aim assist for a player who aims with the mouse (issue #93).
 *
 * Halo 2 scores the target near the crosshair once a picture (sub_001AD4F0, retail player_find_aim_target) and helps in
 * two ways: the view slows down on the target and turns along with it, and shots bend toward it by the score of the hand
 * that fires. That is for a stick. While the first player aims with the mouse the view gets no help and the scores go to
 * nothing where they are made, before they are part of the player's action: every machine in the game sees the same shot,
 * also a real Xbox or an older version of ours. A controller keeps all of it, also one picked up with mouse aim on.
 *
 * What is not help with the aim stays: the crosshair turns red and shows a lock (h2_aim_shown gives the player's own HUD
 * the real score), a sword leaps, a launcher locks on, and a tracking shot follows its target. Those ask for the score:
 * full for the sword and for a target that locks, any at all for tracking. A weapon with a tracking shot can fire plain ones
 * too (the plasma pistol): h2_aim_bend keeps the mark left for tracking out of those. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "gen/recomp_types.h"

int h2_mouse_aiming(void);      /* h2_mouse.c, linux_mouse.c: the first player aims with the mouse now */

#define NONE        0xFFFFFFFFu
#define TRACK_SCORE (1.0f / 15.0f)      /* enough to track; the network sends scores in fifteenths */
enum { W_MELEE = 1, W_LOCK_ON = 2, W_TRACKS = 4 };

static uint32_t s_unit = NONE;          /* the unit whose weapon the player aims: the player's, or the vehicle's */
static uint32_t s_target = NONE;        /* what the crosshair is on, and its real scores */
static float    s_score[2];

static float getf(uint32_t va) { float f; uint32_t u = MEM32(va); memcpy(&f, &u, 4); return f; }
static void  putf(uint32_t va, float f) { uint32_t u; memcpy(&u, &f, 4); MEM32(va) = u; }
static int   guest(uint32_t va) { return va >= 0x10000u && va < 0x84000000u; }

static uint32_t object_at(uint32_t index)
{
    uint32_t pool = MEM32(0x4ECBD0u), headers, o;
    if (index == NONE || !guest(pool)) return 0;
    headers = MEM32(pool + 0x44);
    if (!guest(headers)) return 0;
    o = MEM32(headers + (index & 0xFFFFu) * 12u + 8u);
    return guest(o) ? o : 0;
}

/* The game's own test for a target that a launcher locks on to (sub_0010B270): a flag of the spot aimed at. */
static int locks(uint32_t target)
{
    const uint32_t o = object_at(MEM32(target)), tags = MEM32(0x4F0414u), marker = MEM32(target + 4);
    uint32_t model;
    if (!o || !guest(tags) || marker == NONE) return 0;
    model = MEM32(tags + (MEM32(o) & 0xFFFFu) * 16u + 8u);
    if (!guest(model) || MEM32(model + 0x38u) == NONE) return 0;
    model = MEM32(tags + (MEM32(model + 0x38u) & 0xFFFFu) * 16u + 8u);
    if (!guest(model) || marker >= MEM32(model + 0x68u) || !guest(MEM32(model + 0x6Cu))) return 0;
    return MEM32(MEM32(model + 0x6Cu) + marker * 0x1Cu + 0x14u) & 1u;
}

/* What the weapon in this hand of the unit does with the score. */
static int weapon_kind(uint32_t unit, uint32_t slot_at)
{
    uint32_t w, tags = MEM32(0x4F0414u), def, barrels;
    int32_t slot = (int8_t)MEM8(unit + slot_at), n, i;
    int kind = 0;
    if (slot < 0 || slot > 3 || !guest(tags)) return 0;
    w = object_at(MEM32(unit + 0x218u + (uint32_t)slot * 4u));
    if (!w) return 0;
    def = MEM32(tags + (MEM32(w) & 0xFFFFu) * 16u + 8u);
    if (!guest(def)) return 0;
    if (MEM32(def + 0x12Cu) & (1u << 24)) kind |= W_MELEE;
    if (MEM16(def + 0x294u) == 1) kind |= W_LOCK_ON;
    n = (int32_t)MEM32(def + 0x2D0u);
    barrels = MEM32(def + 0x2D4u);
    if (guest(barrels))
        for (i = 0; i < n && i < 4; i++)
            if (MEM32(barrels + (uint32_t)i * 0xECu) & 1u) kind |= W_TRACKS;
    return kind;
}

/* In sub_001AD4F0: the unit whose weapon decides. */
void h2_aim_unit(uint32_t index) { s_unit = index; }

/* After sub_001AD4F0. target: object, marker, player, ... scores at +0x1C and +0x20; turn: yaw and pitch rates, strength. */
void h2_aim_found(uint32_t user, uint32_t target, uint32_t turn)
{
    static int said;
    uint32_t unit;
    int mouse, first, second;
    float keep = 0.0f;
    if (user != 0) return;
    mouse = h2_mouse_aiming();
    if (mouse != said) {
        said = mouse;
        fprintf(stderr, "[H2-MOUSE] aim assist %s\n", mouse ? "off (mouse)" : "on (controller)");
    }
    s_target = NONE;
    if (!mouse) return;
    putf(turn + 8, 0.0f);
    s_target = MEM32(target);
    s_score[0] = getf(target + 0x1C);
    s_score[1] = getf(target + 0x20);
    unit = object_at(s_unit);
    if (s_target == NONE || !unit) return;
    first = weapon_kind(unit, 0x212u);
    second = weapon_kind(unit, 0x213u);
    if ((first & W_MELEE) || ((first & W_LOCK_ON) && locks(target)))
        keep = s_score[0];
    else if ((first | second) & W_TRACKS)
        keep = s_score[0] < TRACK_SCORE ? s_score[0] : TRACK_SCORE;
    putf(target + 0x1C, keep);
    putf(target + 0x20, 0.0f);
}

/* Around the call that bends a shot (sub_001AD7F0): the mark for tracking bends nothing. aim: the unit's target; 0: after. */
void h2_aim_bend(uint32_t aim)
{
    static uint32_t s_at;
    float score;
    if (!aim) {
        if (s_at) putf(s_at + 0x1C, TRACK_SCORE);
        s_at = 0;
        return;
    }
    score = getf(aim + 0x1C);
    if (score > TRACK_SCORE - 0.0001f && score < TRACK_SCORE + 0.0001f) {
        s_at = aim;
        putf(aim + 0x1C, 0.0f);
    }
}

/* The HUD's reads of a unit's scores (hand 0 or 1): the first player's own are the real ones. */
float h2_aim_shown(uint32_t unit, int hand)
{
    const float score = getf(unit + 0x1E4u + (uint32_t)hand * 4u);
    uint32_t users, players, player;
    if (s_target == NONE || MEM32(unit + 0x1C8u) != s_target) return score;
    users = MEM32(0x4F54F0u);
    players = MEM32(0x4F54F4u);
    if (!guest(users) || !guest(players)) return score;
    player = MEM32(users + 0xCu);
    if (player == NONE || !guest(MEM32(players + 0x44u))) return score;
    player = MEM32(players + 0x44u) + (player & 0xFFFFu) * 0x21Cu;
    return object_at(MEM32(player + 0x2Cu)) == unit ? s_score[hand] : score;
}
