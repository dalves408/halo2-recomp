/* Dedicated server: the tray icon, the console window and the commands it sends (included by h2_server.c).
 *
 * Two processes run the server: the frame process (h2_frame.c, no window of its own here) and the game process (the
 * server's code, the lobby, the web page). The frame process puts an icon in the notification area:
 *   right click: Open UI (the web page), Console, Quit; double click: Console.
 * The console window shows data\logs\server.log as it grows and has a command line. Commands go to the game process
 * through a local named pipe (\\.\pipe\h2server-<hash of the install folder>, local clients only, the same user):
 * one request line, one text reply. A reply line "\x01<prefix>\x02<question>" asks for more: the next line typed is
 * sent as <prefix><answer>, so "kick" lists the players and asks which one. */
#include <ctype.h>
#ifndef H2_LINUX_SERVER
#include <shellapi.h>
#include "h2_qr.inc"
#include "halo_ui.h"      /* the menus' look, for the QR window */
#endif

#ifndef H2_LINUX_SERVER
static void pipe_name(char *out, int n)
{
    uint32_t h = 2166136261u;
    const char *s;
    for (s = s_dir; *s; s++) h = (h ^ (uint8_t)tolower((uint8_t)*s)) * 16777619u;
    snprintf(out, n, "\\\\.\\pipe\\h2server-%08X", h);
}
#endif

/* ======================= game process: the commands ======================= */
static void cmd_ask(Sb *o, const char *prefix, const char *question)
{
    sb_f(o, "\x01%s\x02%s\n", prefix, question);
}
static int cmd_players(Sb *o, int numbered)
{
    WebLobbyPlayer pl[16];
    int n = lobby_list(pl, 16), i, any = 0, selves = 0;
    EnterCriticalSection(&s_mod_cs);
    for (i = 0; i < n; i++) {
        const char *tag = !pl[i].self ? "" : selves++ ? "  (bot on this server)" : "  (this server)";
        if (numbered && pl[i].self) continue;
        sb_f(o, "  %2d  %-16s%s%s\n", pl[i].slot + 1, pl[i].name[0] ? pl[i].name : "?", tag,
             is_banned(&pl[i]) ? "  [banned]" : "");
        any++;
    }
    LeaveCriticalSection(&s_mod_cs);
    if (!any) sb_s(o, numbered ? "  (nobody has joined)\n" : "  (no lobby yet)\n");
    return any;
}
static void cmd_bans(Sb *o)
{
    int i;
    EnterCriticalSection(&s_mod_cs);
    for (i = 0; i < s_ban_n; i++) sb_f(o, "  %2d  %-16s %s\n", i + 1, s_bans[i].name, s_bans[i].id[0] ? "(and their machine)" : "");
    if (!s_ban_n) sb_s(o, "  (no bans)\n");
    LeaveCriticalSection(&s_mod_cs);
}
static void cmd_playlist(Sb *o)
{
    int i, at = s_list_n ? s_list_at % s_list_n : 0;
    EnterCriticalSection(&s_list_cs);
    for (i = 0; i < s_list_n; i++) {
        char line[1200];
        entry_line(&s_list[i], line, sizeof line);
        sb_f(o, "  %2d%s %s\n", i + 1, i == at ? "*" : (i == s_after_at ? ">" : " "), line);
    }
    LeaveCriticalSection(&s_list_cs);
    sb_s(o, "  (* this entry, > the next one)\n");
}
static void cmd_status(Sb *o)
{
    WebLobbyPlayer pl[16];
    int n = lobby_list(pl, 16), i, joined = 0, at = s_list_n ? s_list_at % s_list_n : 0;
    for (i = 0; i < n; i++) if (!pl[i].self) joined++;
    {
        char nm[20], now_as[20];
        srv_name_get("name", nm, sizeof nm);
        wide_to_ascii(0x51DB4Cu, 16, now_as, sizeof now_as);
        if (s_host_bot_named && now_as[0]) sb_f(o, "server name: %s (its own bot plays as %s)\n", nm[0] ? nm : "(none)", now_as);
        else sb_f(o, "server name: %s%s%s%s\n", nm[0] ? nm : "(none)", now_as[0] && _stricmp(now_as, nm) ? " (playing as " : "",
             now_as[0] && _stricmp(now_as, nm) ? now_as : "", now_as[0] && _stricmp(now_as, nm) ? " until the next start)" : "");
    }
    EnterCriticalSection(&s_list_cs);
    if (s_list_n)
        sb_f(o, "%s: %s on %s (playlist %d/%d), %d match(es) played\n", phase_name(s_cur_screen), s_voted ? s_voted_e.type : s_list[at].type,
             s_voted ? s_voted_e.map : s_list[at].map, at + 1, s_list_n, (int)s_matches);
    if (s_after_at >= 0 && s_after_at < s_list_n)
        sb_f(o, "next: %s on %s (entry %ld)\n", s_list[s_after_at].type, s_list[s_after_at].map, s_after_at + 1);
    LeaveCriticalSection(&s_list_cs);
    sb_f(o, "players joined: %d (needs %d to start), lobby %s\n", joined, s_min_players, s_locked ? "LOCKED" : "open");
    sb_f(o, "start delay %d s, countdown %d s, server's own player: %s\n", s_start_delay, s_countdown,
         s_bots >= 4 ? "bot (bots 4)" : s_host_default);
    sb_f(o, "bots on this PC: %u in the game now, setting %d, bot limit %d players\n", session_mine() - 1, s_bots, s_bot_limit);
    {
        const char *shared = h2_bot_difficulty_file();
        char diff[64];
        h2_bot_difficulty_text(g_h2_bot_difficulty, diff, sizeof diff);
        sb_f(o, "bot difficulty: %s%s%s%s\n", diff, shared ? " (shared: " : "", shared ? shared : "", shared ? ")" : "");
    }
    if (s_cur_screen == 231) {
        uint32_t pool = MEM32(0x4F54F4), sbd = MEM32(0x52D898);
        if (pool && MEM32(pool + 0x44)) {
            uint32_t data = MEM32(pool + 0x44);
            sb_s(o, "scores:\n");
            for (i = 0; i < 16; i++) {
                uint32_t e = data + i * 0x21C;
                char nm[48];
                int score = 0;
                if (!MEM16(e)) continue;
                wide_to_utf8(e + 0x44, 16, nm, sizeof nm);
                if (sbd >= 0x80000000u) { score = (int)MEM32(sbd + 0x20C + i * 0x1C); if (score < -999 || score > 9999) score = 0; }
                sb_f(o, "  %-16s %4d   team %d%s\n", nm, score, (int)(int8_t)MEM8(e + 0xC0),
                     MEM32(e + 0x2C) == 0xFFFFFFFFu ? "   (no body)" : "");
            }
        }
    }
}
static void cmd_help(Sb *o)
{
    sb_s(o,
        "Commands (leave out the number or value and the console asks for it):\n"
        "  status              what the server is doing, who is in, the scores\n"
        "  players             the lobby\n"
        "  net                 the network: machines heard, their addresses and traffic\n"
        "  kick <n>            kick player n (they can join again)\n"
        "  ban <n>             kick player n and keep them out (by name and machine)\n"
        "  bans                the ban list\n"
        "  unban <n>           remove ban n\n"
        "  lock / unlock       lock the lobby: anyone new who joins is kicked\n"
        "  start               start the countdown now, however many have joined\n"
        "  end                 end the running match for everyone\n"
        "  playlist            the playlist\n"
        "  goto <n>            play entry n (now in the lobby, else after this match)\n"
        "  skip                play the next entry (now in the lobby, else after this match)\n"
        "  set <name> <value>  min_players, start_delay, countdown, host, bots (0-4), bot_limit (2-16), shuffle (on/off), vote (0-60),\n"
        "                      even_teams (on/off), min_with_bots (on/off), vote_from (playlist, any, teams, or game types), bot_difficulty (auto, easy,\n"
        "                      normal, heroic, legendary, mythic, mixed, or levels with commas between)\n"
        "  devices             the devices signed in to the web page\n"
        "  signout <n>         sign device n out (signout all: every device)\n"
        "  reload              read " SRV_INI_TXT " again (playlist and settings)\n"
        "  web                 open the web page          qr      its QR code for a phone\n"
        "  clear               empty this window\n"
        "  quit                stop the server\n");
}
int nvlink_peers(char *out, int n);   /* the toolkit's network link (nvnet_link.c) */
static int cmd_num(const char *a) { char *e; long v; if (!a || !*a) return -1; v = strtol(a, &e, 10); return *e ? -1 : (int)v; }

/* one command line -> the reply text */
static void cmd_run(char *line, Sb *o)
{
    char *cmd, *a1, *a2, *ctx = NULL;
    int i;
    for (i = 0; line[i]; i++) if (line[i] == '\r' || line[i] == '\n') line[i] = 0;
    cmd = strtok_s(line, " \t", &ctx);
    a1 = strtok_s(NULL, " \t", &ctx);
    a2 = strtok_s(NULL, "", &ctx);
    if (a2) { while (*a2 == ' ' || *a2 == '\t') a2++; trim(a2); if (!*a2) a2 = NULL; }
    if (!cmd) return;
    _strlwr(cmd);
    if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) { cmd_help(o); return; }
    if (!strcmp(cmd, "tip")) {         /* the tray icon's tooltip */
        WebLobbyPlayer pl[16];
        int n = lobby_list(pl, 16), joined = 0;
        for (i = 0; i < n; i++) if (!pl[i].self) joined++;
        sb_f(o, "%s, %d player(s)%s", phase_name(s_cur_screen), joined, s_locked ? ", locked" : "");
        return;
    }
    if (!strcmp(cmd, "status")) { cmd_status(o); return; }
    /* the tray's QR window and Open UI: a one-time sign-in code, and whether it has been used */
    if (!strcmp(cmd, "signcode")) { char k[25]; code_new(k); sb_s(o, k); return; }
    if (!strcmp(cmd, "signcheck")) { code_state(a1 ? a1 : "", o); return; }
    if (!strcmp(cmd, "devices") || !strcmp(cmd, "signout")) {
        int n = cmd_num(a1), all = a1 && !_stricmp(a1, "all");
        int64_t now = web_now();
        EnterCriticalSection(&s_dev_cs);
        if (!strcmp(cmd, "signout") && (all || (n >= 1 && n <= s_dev_n))) {
            if (all) { s_dev_n = 0; devs_save(); srv_log("console: signed out every device\n"); sb_s(o, "Every device is signed out.\n"); }
            else { srv_log("console: signed out: %s\n", s_devs[n - 1].name); sb_f(o, "Signed out %s.\n", s_devs[n - 1].name); dev_drop(n - 1); }
            LeaveCriticalSection(&s_dev_cs);
            return;
        }
        if (a1) sb_f(o, "No device %s.\n", a1);
        for (i = 0; i < s_dev_n; i++) {
            int64_t ago = now - s_devs[i].seen;
            char when[32], ip[16];
            uint32_t a = s_devs[i].ip;
            snprintf(ip, sizeof ip, "%u.%u.%u.%u", a & 255, (a >> 8) & 255, (a >> 16) & 255, a >> 24);
            if (ago < 120) snprintf(when, sizeof when, "now");
            else if (ago < 7200) snprintf(when, sizeof when, "%lld min ago", ago / 60);
            else if (ago < 172800) snprintf(when, sizeof when, "%lld h ago", ago / 3600);
            else snprintf(when, sizeof when, "%lld days ago", ago / 86400);
            sb_f(o, "  %2d  %-34s %-15s  last seen %s\n", i + 1, s_devs[i].name, ip, when);
        }
        if (!s_dev_n) sb_s(o, "  (no devices signed in)\n");
        LeaveCriticalSection(&s_dev_cs);
        if (!strcmp(cmd, "signout") && s_dev_n) cmd_ask(o, "signout ", "Sign out which device? (number, all, Enter to cancel)");
        return;
    }
    if (!strcmp(cmd, "net") || !strcmp(cmd, "network")) {
        static char peers[8192];
        nvlink_peers(peers, sizeof peers);
        sb_s(o, peers);
        return;
    }
    if (!strcmp(cmd, "players") || !strcmp(cmd, "lobby")) { cmd_players(o, 0); return; }
    if (!strcmp(cmd, "bans")) { cmd_bans(o); return; }
    if (!strcmp(cmd, "playlist") || !strcmp(cmd, "list")) { cmd_playlist(o); return; }
    if (!strcmp(cmd, "kick") || !strcmp(cmd, "ban")) {
        int ban = !strcmp(cmd, "ban"), n = cmd_num(a1);
        char nm[48] = "";
        const char *err;
        if (n < 1) {
            if (a1) sb_f(o, "\"%s\" is not a player number.\n", a1);
            if (!cmd_players(o, 1)) return;
            cmd_ask(o, ban ? "ban " : "kick ", ban ? "Ban which player? (number, Enter to cancel)" : "Kick which player? (number, Enter to cancel)");
            return;
        }
        err = mod_kick(n - 1, ban, "console", nm, sizeof nm);
        if (err) sb_f(o, "Not done: %s.\n", err);
        else sb_f(o, ban ? "Banned %s: kicked now and whenever they join.\n" : "Kicked %s.\n", nm);
        return;
    }
    if (!strcmp(cmd, "unban")) {
        int n = cmd_num(a1);
        if (n < 1) { cmd_bans(o); if (s_ban_n) cmd_ask(o, "unban ", "Remove which ban? (number, Enter to cancel)"); return; }
        sb_s(o, mod_unban(n - 1, "console") ? "Ban removed.\n" : "No such ban.\n");
        return;
    }
    if (!strcmp(cmd, "lock") || !strcmp(cmd, "unlock")) {
        mod_lock(!strcmp(cmd, "lock"), "console");
        sb_s(o, !strcmp(cmd, "lock") ? "Lobby locked: anyone new who joins is kicked.\n" : "Lobby open.\n");
        return;
    }
    if (!strcmp(cmd, "start")) {
        if (s_cur_screen != 14) { sb_s(o, "Not in the lobby: nothing to start.\n"); return; }
        InterlockedExchange(&s_cmd_start, 1);
        sb_s(o, "Starting now.\n");
        return;
    }
    if (!strcmp(cmd, "end")) {
        if (s_cur_screen != 231) { sb_s(o, "No match is running.\n"); return; }
        if (!a1) { cmd_ask(o, "end ", "End the match for everyone? (y/n)"); return; }
        if (tolower((uint8_t)a1[0]) != 'y') { sb_s(o, "Left running.\n"); return; }
        srv_log("console: end the match\n");
        InterlockedExchange(&s_want_end, 1);
        sb_s(o, "Ending the match.\n");
        return;
    }
    if (!strcmp(cmd, "goto") || !strcmp(cmd, "skip")) {
        int n = !strcmp(cmd, "skip") ? (s_list_n ? (s_list_at % s_list_n + 1) % s_list_n + 1 : 0) : cmd_num(a1);
        if (n < 1 || n > s_list_n) {
            if (a1) sb_f(o, "No entry %s.\n", a1);
            cmd_playlist(o);
            cmd_ask(o, "goto ", "Play which entry? (number, Enter to cancel)");
            return;
        }
        InterlockedExchange(&s_cmd_goto, n - 1);
        sb_f(o, s_cur_screen == 14 ? "Setting up entry %d now.\n" : "Entry %d plays after this match.\n", n);
        return;
    }
    if (!strcmp(cmd, "set")) {
        static const char *names[] = { "min_players", "start_delay", "countdown", "host", "bots", "name", "bot1", "bot2", "bot3", "bot_limit", "shuffle", "vote", "vote_from", "bot_difficulty", "even_teams", "min_with_bots" };
        int k = -1, v;
        if (a1) { if (cmd_num(a1) >= 1 && cmd_num(a1) <= 16) k = cmd_num(a1) - 1;
                  else for (i = 0; i < 16; i++) if (!_stricmp(a1, names[i])) k = i; }
        if (k < 0) {
            sb_f(o, "  1  min_players   %-10d  players needed besides the server (1-15)\n", s_min_players);
            sb_f(o, "  2  start_delay   %-10d  seconds to wait once enough have joined (0-600)\n", s_start_delay);
            sb_f(o, "  3  countdown     %-10d  the lobby's countdown in seconds (3-60)\n", s_countdown);
            sb_f(o, "  4  host          %-10s  the server's own player: spectator or bot\n", s_host_default);
            sb_f(o, "  5  bots          %-10d  bots on this PC (0-4; 4 = the server's own player too)\n", s_bots);
            {
                char nm[20], key[8];
                int b;
                srv_name_get("name", nm, sizeof nm);
                sb_f(o, "  6  name          %-16s  the name in the System Link game list (next start)\n", nm[0] ? nm : "(none)");
                for (b = 1; b <= 3; b++) {
                    snprintf(key, sizeof key, "bot%d", b);
                    srv_name_get(key, nm, sizeof nm);
                    sb_f(o, "  %d  bot%d          %-16s  bot %d's name (next start; \"-\" = its own)\n", 6 + b, b, nm[0] ? nm : "(its own)", b);
                }
                sb_s(o, "     (bot 4 is the server's own player: it has one of the bots' built-in names)\n");
                sb_f(o, " 10  bot_limit     %-10d  bots never fill the lobby past this many players: they leave to make room (2-16)\n", s_bot_limit);
                sb_f(o, " 11  shuffle       %-10s  the playlist in a random order, every entry once before a new order (on or off)\n", s_shuffle ? "on" : "off");
                sb_f(o, " 12  vote          %-10d  after a match the players vote between three maps for this many seconds (5-60, 0: off)\n", s_vote_secs);
                sb_f(o, " 13  vote_from     %-10s  what the vote offers: playlist, any (any map, any game type), teams (any team game type) or game types\n", s_vote_from);
                {
                    char diff[64];
                    h2_bot_difficulty_text(g_h2_bot_difficulty, diff, sizeof diff);
                    sb_f(o, " 14  bot_difficulty %-9s  the bots' level: auto (learned), easy, normal, heroic, legendary, mythic, mixed or a list\n", diff);
                }
                sb_f(o, " 15  even_teams    %-10s  team games: who joins goes to the smaller team, evened out in the lobby (on or off)\n", s_even_teams ? "on" : "off");
                sb_f(o, " 16  min_with_bots %-10s  the bots count for min_players too (on or off)\n", s_min_with_bots ? "on" : "off");
            }
            cmd_ask(o, "set ", "Change which setting? (number or name, Enter to cancel)");
            return;
        }
        if (!a2) {
            char pre[48], q[128];
            snprintf(pre, sizeof pre, "set %s ", names[k]);
            snprintf(q, sizeof q, k == 13 ? "New value for %s? (auto, easy, normal, heroic, legendary, mythic, mixed, or a list)" : k == 3 ? "New value for %s? (spectator or bot)" : k == 4 ? "New value for %s? (0-4)" : k == 9 ? "New value for %s? (2-16)" : k == 10 ? "New value for %s? (on or off)" : k == 11 ? "New value for %s? (5-60 seconds, 0: off)" : k == 12 ? "New value for %s? (playlist, any, or game types with commas between)" : "New value for %s?", names[k]);
            cmd_ask(o, pre, q);
            return;
        }
        if (k == 13) {
            const char *err;
            char diff[64], *last = strrchr(a2, ' ');
            int yes = last && (!_stricmp(last + 1, "y") || !_stricmp(last + 1, "yes"));
            int no = last && (!_stricmp(last + 1, "n") || !_stricmp(last + 1, "no"));
            if (no) { sb_s(o, "Left on auto.\n"); return; }
            if (yes) *last = 0;
            if (!g_h2_bot_difficulty && h2_bot_difficulty_parse(a2) && !yes) {     /* off auto: only after a yes */
                char pre[128];
                snprintf(pre, sizeof pre, "set bot_difficulty %s ", a2);
                sb_s(o, SRV_DIFF_NOTE "\n");
                cmd_ask(o, pre, "Use this level? (y/n)");
                return;
            }
            err = srv_set_bot_difficulty(a2, "console");
            if (err) { sb_f(o, "Not saved: %s.\n", err); return; }
            h2_bot_difficulty_text(g_h2_bot_difficulty, diff, sizeof diff);
            sb_f(o, "Saved: bot difficulty %s. The bots in a match draw their level again now.%s\n", diff,
                 h2_bot_difficulty_file() ? " Shared with the game and the other servers on this PC." : "");
            return;
        }
        if (k == 15) {
            v = !_stricmp(a2, "on") || !strcmp(a2, "1") ? 1 : !_stricmp(a2, "off") || !strcmp(a2, "0") ? 0 : -1;
            if (v < 0) { sb_s(o, "min_with_bots is on or off.\n"); return; }
            srv_set_min_bots(v, "console");
            sb_f(o, "Saved: bots count for min_players: %s.\n", s_min_with_bots ? "on" : "off");
            return;
        }
        if (k == 14) {
            v = !_stricmp(a2, "on") || !strcmp(a2, "1") ? 1 : !_stricmp(a2, "off") || !strcmp(a2, "0") ? 0 : -1;
            if (v < 0) { sb_s(o, "even_teams is on or off.\n"); return; }
            srv_set_even(v, "console");
            sb_f(o, "Saved: even teams %s.\n", s_even_teams ? "on" : "off");
            return;
        }
        if (k == 10) {
            v = !_stricmp(a2, "on") || !strcmp(a2, "1") ? 1 : !_stricmp(a2, "off") || !strcmp(a2, "0") ? 0 : -1;
            if (v < 0) { sb_s(o, "shuffle is on or off.\n"); return; }
            srv_set_shuffle(v, "console");
            sb_f(o, "Saved: shuffle %s, from the next match.\n", s_shuffle ? "on (random order)" : "off (top to bottom)");
            return;
        }
        if (k == 12) {
            srv_set_vote(s_vote_secs, a2, "console");
            sb_f(o, "Saved: the vote offers %s.\n", !_stricmp(s_vote_from, "playlist") ? "entries of the playlist"
                 : !_stricmp(s_vote_from, "any") ? "any map with any game type"
                 : !_stricmp(s_vote_from, "teams") ? "any map with any team game type" : s_vote_from);
            return;
        }
        if (k == 11) {
            v = cmd_num(a2);
            if (v < 0) { sb_s(o, "vote is 0 (off) or 5 to 60 seconds.\n"); return; }
            srv_set_vote(v, NULL, "console");
            if (s_vote_secs) sb_f(o, "Saved: %d seconds to vote after each match.\n", s_vote_secs);
            else sb_s(o, "Saved: no map vote.\n");
            return;
        }
        if (k == 9) {
            v = cmd_num(a2);
            if (v < 2 || v > 16) { sb_s(o, "bot_limit is 2 to 16.\n"); return; }
            srv_set_bot_limit(v, "console");
            sb_f(o, "Saved: bots never fill the lobby past %d players. They leave to make room in the lobby now.\n", s_bot_limit);
            return;
        }
        if (k >= 5) {
            const char *err = srv_set_name(k - 5, strcmp(a2, "-") ? a2 : "", "console");
            if (err) { sb_f(o, "Not saved: %s.\n", err); return; }
            sb_s(o, "Saved. The new name is used when the server starts next (quit and start it again).\n");
            return;
        }
        if (k == 4) {
            v = cmd_num(a2);
            if (v < 0 || v > 4) { sb_s(o, "bots is 0 to 4.\n"); return; }
            srv_set_bots(v, "console");
            sb_f(o, "Saved: bots %d. They join or leave in the lobby, between matches.\n", s_bots);
            return;
        }
        if (k == 3) {
            if (_stricmp(a2, "spectator") && _stricmp(a2, "bot")) { sb_s(o, "host is spectator or bot.\n"); return; }
            srv_settings(-9999, -9999, -9999, a2, "console");
        } else {
            v = cmd_num(a2);
            if (v < 0) { sb_f(o, "\"%s\" is not a number.\n", a2); return; }
            srv_settings(k == 0 ? v : -9999, k == 1 ? v : -9999, k == 2 ? v : -9999, NULL, "console");
        }
        sb_f(o, "Saved: min_players %d, start_delay %d s, countdown %d s, host %s.\n", s_min_players, s_start_delay,
             s_countdown, s_host_default);
        return;
    }
    if (!strcmp(cmd, "reload")) {
        load_config();
        srv_log("console: " SRV_INI_TXT " read again (%d playlist entries)\n", s_list_n);
        sb_f(o, "Read " SRV_INI_TXT " again: %d playlist entries. The running match keeps its settings.\n", s_list_n);
        return;
    }
    sb_f(o, "Unknown command \"%s\". Type help for the list.\n", cmd);
}

#ifdef H2_LINUX_SERVER
/* Linux: the same one-line requests on a local socket (data/server.sock: "h2server console" connects to it), and the
 * server's own terminal when it has one (docker run -it, docker attach). A reply line "\x01<prefix>\x02<question>"
 * asks: the next line typed is sent as <prefix><answer>. */
#include <sys/un.h>
static void cmd_sock_path(char *out, int n)
{
    int i;
    snprintf(out, n, "%s/data/server.sock", s_dir);
    for (i = 0; out[i]; i++) if (out[i] == '\\') out[i] = '/';
}
static DWORD WINAPI cmd_sock_thread(void *arg)
{
    struct sockaddr_un a;
    int ls;
    (void)arg;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    cmd_sock_path(a.sun_path, sizeof a.sun_path);
    unlink(a.sun_path);
    ls = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 4) != 0) {
        srv_log("console: no socket at %s (%s)\n", a.sun_path, strerror(errno));
        return 0;
    }
    chmod(a.sun_path, 0600);
    for (;;) {
        static char in[4096];
        int c = accept(ls, NULL, NULL), got = 0, r;
        if (c < 0) { Sleep(200); continue; }
        while (got < (int)sizeof in - 1 && (r = (int)recv(c, in + got, sizeof in - 1 - got, 0)) > 0) {
            got += r;
            if (memchr(in, '\n', got)) break;
        }
        if (got > 0) {
            Sb o = {0};
            in[got] = 0;
            in[strcspn(in, "\r\n")] = 0;
            cmd_run(in, &o);
            if (o.p) send(c, o.p, o.n, MSG_NOSIGNAL);
            sb_free(&o);
        }
        close(c);
    }
}
/* the terminal: one command a line; a question's prefix goes in front of the next line */
static void cmd_print(const char *p, char *prefix, int pn)
{
    prefix[0] = 0;
    while (p && *p) {
        const char *e = strchr(p, '\n'), *end = e ? e : p + strlen(p);
        if (*p == 1) {
            const char *q = memchr(p, 2, end - p);
            if (q) {
                snprintf(prefix, pn, "%.*s", (int)(q - p - 1), p + 1);
                fprintf(stdout, "%.*s ", (int)(end - q - 1), q + 1);
            }
        } else fprintf(stdout, "%.*s\n", (int)(end - p), p);
        p = e ? e + 1 : NULL;
    }
    fflush(stdout);
}
static DWORD WINAPI cmd_tty_thread(void *arg)
{
    char line[1024], prefix[128] = "", full[1200];
    (void)arg;
    fprintf(stdout, "Halo 2 server console: type help for the commands.\n");
    fflush(stdout);
    while (fgets(line, sizeof line, stdin)) {
        Sb o = {0};
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] && !prefix[0]) continue;
        snprintf(full, sizeof full, "%s%s", prefix, line);
        if (prefix[0] && !line[0]) { prefix[0] = 0; fprintf(stdout, "Cancelled.\n"); fflush(stdout); continue; }
        cmd_run(full, &o);
        cmd_print(o.p, prefix, sizeof prefix);
        sb_free(&o);
    }
    return 0;
}
/* server_main.c: 1 while the tray icon is up (tray_linux.c). The terminal it may have been started from is then
 * not a console: "h2server -cli" is the server in a terminal. */
int g_h2_server_tray;
static void cmd_pipe_start(void)
{
    CreateThread(NULL, 0, cmd_sock_thread, NULL, 0, NULL);
    /* H2_CONSOLE_STDIN=1: read a pipe too (the Android test, where SELinux refuses the socket) */
    if (!g_h2_server_tray && (isatty(0) || getenv("H2_CONSOLE_STDIN"))) CreateThread(NULL, 0, cmd_tty_thread, NULL, 0, NULL);
}
/* tray_linux.c: a console command's reply (the tooltip, a sign-in code), as the socket's clients get it */
int h2_server_cmd(const char *line, char *out, int n)
{
    char in[256];
    Sb o = {0};
    snprintf(in, sizeof in, "%s", line);
    cmd_run(in, &o);
    snprintf(out, n, "%s", o.p ? o.p : "");
    sb_free(&o);
    return 1;
}
/* lcd_hat.c (the Raspberry Pi's LCD HAT): what the server is doing now */
#include "../linux-server/lcd_hat.h"
int h2_server_ini_int(const char *sec, const char *key, int def) { return GetPrivateProfileIntA(sec, key, def, s_ini); }
int h2_server_lcd_info(H2LcdInfo *o)
{
    WebLobbyPlayer pl[16];
    int n, i, selves = 0;
    memset(o, 0, sizeof *o);
    if (s_cur_screen < 0) return 0;
    wide_to_ascii(0x51DB4Cu, 16, o->name, sizeof o->name);
    snprintf(o->phase, sizeof o->phase, "%s", phase_name(s_cur_screen));
    EnterCriticalSection(&s_list_cs);
    if (s_list_n) {
        const SrvEntry *e = s_voted ? &s_voted_e : &s_list[s_list_at % s_list_n];
        snprintf(o->type, sizeof o->type, "%s", e->type);
        snprintf(o->map, sizeof o->map, "%s", e->map);
    }
    LeaveCriticalSection(&s_list_cs);
    n = lobby_list(pl, 16);
    for (i = 0; i < n; i++) {
        if (!pl[i].self) o->joined++;
        else if (selves++ || s_bots >= 4 || !_stricmp(s_host_default, "bot"))
            o->bots_now++;                      /* the first of this machine's players is the server itself: a bot
                                                 * only with bots 4 or host=bot (else a spectator) */
    }
    o->web_port = s_web_on ? s_web_port : 0;
    o->entry = s_list_n ? s_list_at % s_list_n : 0;
    o->entries = s_list_n;
    o->matches = (int)s_matches;
    o->locked = s_locked;
    o->min_players = s_min_players;
    o->start_in_ms = s_cur_screen == 14 && !s_start_done ? (int)s_enough_at : -1;
    EnterCriticalSection(&s_list_cs);
    if (s_after_at >= 0 && s_after_at < s_list_n) {
        snprintf(o->next_type, sizeof o->next_type, "%s", s_list[s_after_at].type);
        snprintf(o->next_map, sizeof o->next_map, "%s", s_list[s_after_at].map);
    } else if (s_list_n > 1 && !s_shuffle) {
        const SrvEntry *e = &s_list[(s_list_at + 1) % s_list_n];
        snprintf(o->next_type, sizeof o->next_type, "%s", e->type);
        snprintf(o->next_map, sizeof o->next_map, "%s", e->map);
    }
    LeaveCriticalSection(&s_list_cs);
    return 1;
}
/* the lobby, numbered as the console's kick / ban take them (slot + 1) */
int h2_server_lcd_players(H2LcdPlayer *p, int max)
{
    WebLobbyPlayer pl[16];
    int n = lobby_list(pl, 16), i, k = 0, selves = 0;
    EnterCriticalSection(&s_mod_cs);
    for (i = 0; i < n && k < max; i++, k++) {
        memset(&p[k], 0, sizeof p[k]);
        p[k].slot = pl[i].slot;
        snprintf(p[k].name, sizeof p[k].name, "%s", pl[i].name[0] ? pl[i].name : "?");
        p[k].self = pl[i].self;
        p[k].bot = pl[i].self && (selves++ || s_bots >= 4 || !_stricmp(s_host_default, "bot"));   /* as h2_server_lcd_info */
        p[k].banned = is_banned(&pl[i]);
    }
    LeaveCriticalSection(&s_mod_cs);
    return k;
}
/* a running match's players and scores (as the web page's scoreboard) */
int h2_server_lcd_scores(H2LcdPlayer *p, int max)
{
    uint32_t pool = MEM32(0x4F54F4), sbd = MEM32(0x52D898), data;
    int i, k = 0;
    if (s_cur_screen != 231 || !pool || !(data = MEM32(pool + 0x44))) return 0;
    for (i = 0; i < 16 && k < max; i++) {
        uint32_t e = data + i * 0x21C;
        if (!MEM16(e)) continue;
        memset(&p[k], 0, sizeof p[k]);
        wide_to_ascii(e + 0x44, 16, p[k].name, sizeof p[k].name);
        p[k].team = (int)(int8_t)MEM8(e + 0xC0);
        if (sbd >= 0x80000000u) {
            int s = (int)MEM32(sbd + 0x20C + i * 0x1C);
            if (s >= -999 && s <= 9999) { p[k].score = s; p[k].has_score = 1; }
        }
        k++;
    }
    return k;
}
int h2_server_lcd_bans(char (*names)[24], int max)
{
    int i, k = 0;
    EnterCriticalSection(&s_mod_cs);
    for (i = 0; i < s_ban_n && k < max; i++) snprintf(names[k++], 24, "%s", s_bans[i].name[0] ? s_bans[i].name : "?");
    LeaveCriticalSection(&s_mod_cs);
    return k;
}
int h2_server_lcd_playlist(char (*lines)[160], int max, int *at, int *next)
{
    int i, k = 0;
    EnterCriticalSection(&s_list_cs);
    for (i = 0; i < s_list_n && k < max; i++) entry_line(&s_list[i], lines[k++], 160);
    if (at) *at = s_list_n ? s_list_at % s_list_n : 0;
    if (next) *next = s_after_at >= 0 && s_after_at < s_list_n ? (int)s_after_at : -1;
    LeaveCriticalSection(&s_list_cs);
    return k;
}
int h2_server_lcd_playlist_save(const char *text)
{
    int n = save_playlist(text);
    if (n) srv_log("LCD: playlist saved (%d entries)\n", n);
    return n;
}
/* the maps and game types the game knows (as the web page's lists) */
int h2_server_lcd_tables(char (*maps)[32], int *nmaps, char (*types)[32], int *ntypes, int max)
{
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    *nmaps = *ntypes = 0;
    if (ui && (t = MEM32(ui + 0x17C)) != 0) {
        n = MEM32(t + 0x10); e = MEM32(t + 0x14);
        for (k = 0; e && k < n && k < 200 && *nmaps < max; k++) {
            if ((int)MEM32(e + k * 0xC64) < 0) continue;
            wide_to_ascii(e + k * 0xC64 + 8, 32, maps[*nmaps], 32);
            if (maps[*nmaps][0]) (*nmaps)++;
        }
    }
    if ((t = MEM32(0x52D4A4)) != 0) {
        n = MEM32(t);
        for (k = 0; k < n && k < 200 && *ntypes < max; k++) {
            if (MEM32(t + 4 + k * 0x1E4 + 4 + 0x44) == 0) continue;
            wide_to_ascii(t + 4 + k * 0x1E4 + 8, 32, types[*ntypes], 32);
            if (types[*ntypes][0]) (*ntypes)++;
        }
    }
    return *nmaps + *ntypes;
}
int h2_server_lcd_settings(H2LcdSettings *s)
{
    int b;
    memset(s, 0, sizeof *s);
    s->min_players = s_min_players; s->start_delay = s_start_delay; s->countdown = s_countdown;
    s->bots = s_bots; s->bot_limit = s_bot_limit; s->shuffle = s_shuffle; s->host_bot = !_stricmp(s_host_default, "bot");
    s->score = s_score_default; s->time = s_minutes_default;
    s->web_on = GetPrivateProfileIntA("web", "enabled", 1, s_ini);
    s->web_port = GetPrivateProfileIntA("web", "port", 8080, s_ini);
    srv_name_get("name", s->name, sizeof s->name);
    for (b = 0; b < 3; b++) {
        char key[8];
        snprintf(key, sizeof key, "bot%d", b + 1);
        srv_name_get(key, s->bot_name[b], sizeof s->bot_name[b]);
    }
    return 1;
}
int h2_server_ini_str(const char *sec, const char *key, const char *def, char *out, int n)
{
    GetPrivateProfileStringA(sec, key, def, out, n, s_ini);
    return out[0] != 0;
}
int h2_server_ini_set(const char *sec, const char *key, const char *val)
{
    if (!WritePrivateProfileStringA(sec, key, val, s_ini)) return 0;
    srv_log("LCD: [%s] %s = %s\n", sec, key, val);
    load_config();
    return 1;
}
/* the web page's address with a one-time sign-in code, as a QR code (the tray menu's QR window does the same), with
 * this machine's address as other machines reach it (ip, from the LCD) in place of 127.0.0.1 */
#include "h2_qr.inc"
int h2_server_web_url(char *out, int n);
int h2_server_lcd_qr(const char *ip, uint8_t *dark, int max, char *url, int url_n)
{
    QrCode q;
    int x, y;
    const char *p;
    if (!h2_server_web_url(url, url_n)) return 0;
    if ((p = strstr(url, "127.0.0.1")) != NULL && ip && ip[0]) {
        char rest[160];
        snprintf(rest, sizeof rest, "%s", p + 9);
        snprintf(url + (p - url), url_n - (int)(p - url), "%s%s", ip, rest);
    }
    if (!qr_encode(url, &q) || q.size * q.size > max) return 0;
    for (y = 0; y < q.size; y++)
        for (x = 0; x < q.size; x++) dark[y * q.size + x] = q.m[y][x];
    return q.size;
}

/* tray_linux.c: the web page's address, signed in with a one-time code; 0 when the page is off (no password) */
int h2_server_web_url(char *out, int n)
{
    char pw[8] = "", k[64] = "";
    int port = GetPrivateProfileIntA("web", "port", 8080, s_ini);
    const char *e = getenv("H2_WEB_PORT"), *ep = getenv("H2_WEB_PASSWORD");
    if (e && atoi(e) > 0) port = atoi(e);
    GetPrivateProfileStringA("web", "password", "", pw, sizeof pw, s_ini);
    if (!GetPrivateProfileIntA("web", "enabled", 1, s_ini) || !(pw[0] || (ep && *ep))) return 0;
    h2_server_cmd("signcode", k, sizeof k);
    if (strlen(k) == 24) snprintf(out, n, "http://127.0.0.1:%d/k/%s", port, k);
    else snprintf(out, n, "http://127.0.0.1:%d/", port);
    return 1;
}
/* "h2server console [command]": a client for a running server's socket (the install folder is the current one or
 * H2_DIR). With a command: runs it and prints the reply; without: a prompt until Ctrl+D. */
int h2_server_console_client(int argc, char **argv)
{
    char path[512], line[1024], prefix[128] = "", full[1200];
    int once = argc > 0, i;
    const char *dir = getenv("H2_DIR");
    for (;;) {
        struct sockaddr_un a;
        int c, r;
        Sb o = {0};
        if (once) {
            full[0] = 0;
            for (i = 0; i < argc; i++) { strncat(full, argv[i], sizeof full - strlen(full) - 2); if (i + 1 < argc) strcat(full, " "); }
        } else {
            fprintf(stdout, "> "); fflush(stdout);
            if (!fgets(line, sizeof line, stdin)) return 0;
            line[strcspn(line, "\r\n")] = 0;
            if (!line[0] && !prefix[0]) continue;
            if (prefix[0] && !line[0]) { prefix[0] = 0; fprintf(stdout, "Cancelled.\n"); continue; }
            snprintf(full, sizeof full, "%s%s", prefix, line);
        }
        memset(&a, 0, sizeof a);
        a.sun_family = AF_UNIX;
        snprintf(path, sizeof path, "%s/data/server.sock", dir && *dir ? dir : ".");
        snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
        c = socket(AF_UNIX, SOCK_STREAM, 0);
        if (c < 0 || connect(c, (struct sockaddr *)&a, sizeof a) != 0) {
            fprintf(stderr, "No server running here (%s). Run this in the server's folder, or set H2_DIR.\n", path);
            return 1;
        }
        strcat(full, "\n");
        send(c, full, strlen(full), MSG_NOSIGNAL);
        while ((r = (int)recv(c, line, sizeof line, 0)) > 0) sb_add(&o, line, (size_t)r);
        close(c);
        if (o.p) { sb_s(&o, ""); cmd_print(o.p, prefix, sizeof prefix); }
        sb_free(&o);
        if (once) return 0;
    }
}
#else
int h2_server_web_set_password(const char *pw);    /* h2_server_web.inc */
static DWORD WINAPI cmd_pipe_thread(void *arg)
{
    char name[64];
    (void)arg;
    pipe_name(name, sizeof name);
    for (;;) {
        static char in[4096];
        DWORD got = 0, w;
        HANDLE h = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 65536, 4096, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) { Sleep(1000); continue; }
        if (ConnectNamedPipe(h, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
            if (ReadFile(h, in, sizeof in - 1, &got, NULL) || GetLastError() == ERROR_MORE_DATA) {
                Sb o = {0};
                in[got] = 0;
                if (!memcmp(in, "\x01webpw\x02", 7)) {
                    /* the tray's "Open UI (Create Password to Enable)" (frame process, ui_pw_save): set it here,
                     * where the web page runs; not a console command, so it is never echoed or logged */
                    sb_s(&o, h2_server_web_set_password(in + 7) == 0 ? "ok" : "bad");
                    SecureZeroMemory(in, sizeof in);
                } else cmd_run(in, &o);
                if (!o.p) sb_s(&o, "");
                WriteFile(h, o.p, (DWORD)(o.n > 65000 ? 65000 : o.n), &w, NULL);
                FlushFileBuffers(h);
                sb_free(&o);
            }
            DisconnectNamedPipe(h);
        }
        CloseHandle(h);
    }
}
static void cmd_pipe_start(void)
{
    CreateThread(NULL, 0, cmd_pipe_thread, NULL, 0, NULL);
}
#endif

#ifndef H2_LINUX_SERVER
/* ======================= frame process: the tray icon and the console window ======================= */
#define UI_TRAY_MSG   (WM_APP + 0x60)
#define UI_SEND       (WM_APP + 0x61)
#define UI_ID_OPEN    1
#define UI_ID_CONSOLE 2
#define UI_ID_QUIT    3
#define UI_ID_QR      4
#define UI_ID_NAME    5
#define UI_ID_NAME_ED 30
#define UI_ID_QR_ADDR 20
#define UI_ID_LOG     10
#define UI_ID_ASK     11
#define UI_ID_IN      12
#define UI_ID_SEND    13

static HWND s_ui_frame, s_con, s_con_log, s_con_ask, s_con_in, s_con_send;
static UINT s_ui_taskbar_msg;
static HICON s_ui_icon, s_ui_icon_big;
static HFONT s_ui_font;
static HBRUSH s_ui_bg, s_ui_bg_in;
static long s_ui_log_at;
static char s_ui_prefix[96];
static WNDPROC s_ui_in_proc;
static char s_ui_hist[32][256];
static int s_ui_hist_n, s_ui_hist_at;
static int s_ui_cli;            /* -cli: this terminal instead of the tray (h2_server_terminal_open) */
static FILE *s_cli_out;         /* the terminal (stdout itself goes into the game's log, h2_diag.c) */
static HANDLE s_cli_out_h;      /* the stdout this program was started with (h2_server_cli_early) */
#define UI_CLI_LINE   (WM_APP + 0x62)
#define UI_RESTART_MSG (WM_APP + 0x63)   /* the web page's Restart Server (h2_server_web.inc) */

static WCHAR *ui_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    WCHAR *w = (WCHAR *)malloc((n > 0 ? n : 1) * sizeof(WCHAR));
    if (!w) return NULL;
    if (n <= 0) { w[0] = 0; return w; }
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}
/* append UTF-8 text with \n line ends; stay at the bottom unless the user scrolled up */
static void ui_append(const char *text)
{
    size_t n = strlen(text), i, k = 0;
    char *crlf;
    WCHAR *w;
    int len, first, lines, at_bottom;
    RECT r;
    TEXTMETRICW tm;
    HDC dc;
    if (s_ui_cli && n) { if (s_cli_out) { fputs(text, s_cli_out); fflush(s_cli_out); } return; }
    if (!s_con_log || !n) return;
    crlf = (char *)malloc(n * 2 + 1);
    if (!crlf) return;
    for (i = 0; i < n; i++) { if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) crlf[k++] = '\r'; crlf[k++] = text[i]; }
    crlf[k] = 0;
    w = ui_wide(crlf);
    free(crlf);
    if (!w) return;
    dc = GetDC(s_con_log); SelectObject(dc, s_ui_font); GetTextMetricsW(dc, &tm); ReleaseDC(s_con_log, dc);
    GetClientRect(s_con_log, &r);
    first = (int)SendMessageW(s_con_log, EM_GETFIRSTVISIBLELINE, 0, 0);
    lines = (int)SendMessageW(s_con_log, EM_GETLINECOUNT, 0, 0);
    at_bottom = first + (r.bottom / (tm.tmHeight ? tm.tmHeight : 16)) >= lines - 1;
    len = GetWindowTextLengthW(s_con_log);
    if (len > 400000) {                          /* keep the window's text bounded: drop the oldest half */
        SendMessageW(s_con_log, EM_SETSEL, 0, 200000);
        SendMessageW(s_con_log, EM_REPLACESEL, FALSE, (LPARAM)L"");
        len = GetWindowTextLengthW(s_con_log);
        first = 0;
    }
    SendMessageW(s_con_log, WM_SETREDRAW, FALSE, 0);
    SendMessageW(s_con_log, EM_SETSEL, len, len);
    SendMessageW(s_con_log, EM_REPLACESEL, FALSE, (LPARAM)w);
    if (at_bottom) SendMessageW(s_con_log, EM_SCROLLCARET, 0, 0);
    else {
        int now = (int)SendMessageW(s_con_log, EM_GETFIRSTVISIBLELINE, 0, 0);
        SendMessageW(s_con_log, EM_LINESCROLL, 0, first - now);
    }
    SendMessageW(s_con_log, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(s_con_log, NULL, TRUE);
    free(w);
}
static void ui_set_ask(const char *q)
{
    if (s_ui_cli) { if (q && *q && s_cli_out) { fprintf(s_cli_out, "%s ", q); fflush(s_cli_out); } return; }
    WCHAR *w = ui_wide(q && *q ? q : "Type a command and press Enter (help lists them).");
    if (w) { SetWindowTextW(s_con_ask, w); free(w); }
}
/* the log's new whole lines (from = -1: the last 32 KB) */
static void ui_tail(int from_end)
{
    char p[MAX_PATH], *buf;
    FILE *f;
    long size, n, cut;
    snprintf(p, sizeof p, "%s\\%s\\logs\\server.log", s_dir, h2_data_name());
    if ((f = fopen(p, "rb")) == NULL) return;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    if (from_end) s_ui_log_at = size > 32768 ? size - 32768 : 0;
    if (size < s_ui_log_at) s_ui_log_at = 0;     /* a new log */
    n = size - s_ui_log_at;
    if (n <= 0 || (buf = (char *)malloc(n + 1)) == NULL) { fclose(f); return; }
    fseek(f, s_ui_log_at, SEEK_SET);
    n = (long)fread(buf, 1, n, f);
    fclose(f);
    for (cut = n; cut > 0 && buf[cut - 1] != '\n'; cut--) {}
    if (cut > 0) {
        char *start = buf;
        buf[cut] = 0;
        if (from_end && s_ui_log_at) { char *nl = strchr(buf, '\n'); if (nl) start = nl + 1; }
        s_ui_log_at += cut;
        ui_append(start);
    }
    free(buf);
}
static int ui_call(const char *line, char *out, int outn)
{
    char name[64];
    DWORD got = 0;
    int tries = 0;
    pipe_name(name, sizeof name);
    /* the game side has one pipe instance and opens it again after each call: right after another call (the
     * tooltip, the QR window's check) it can be missing for a moment, so try again briefly */
    while (!CallNamedPipeA(name, (void *)line, (DWORD)strlen(line), out, outn - 1, &got, 3000) && GetLastError() != ERROR_MORE_DATA) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND || ++tries > 20) { out[0] = 0; return 0; }
        Sleep(25);
    }
    out[got] = 0;
    return 1;
}
static void ui_pw_show(void);
static void ui_web(void)
{
    char pw[8] = "", url[96];
    int port = GetPrivateProfileIntA("web", "port", 8080, s_ini);
    GetPrivateProfileStringA("web", "password", "", pw, sizeof pw, s_ini);
    if (!GetPrivateProfileIntA("web", "enabled", 1, s_ini) || !pw[0]) {
        if (s_ui_cli) {
            ui_append("  The web page has no password yet: open it in a browser (the address is in the log) and create one there,\n"
                      "  or set [web] password= in " SRV_INI_TXT ".\n");
            return;
        }
        ui_pw_show();                   /* "Open UI (Create Password to Enable)", as the Linux tray */
        return;
    }
    {   /* with a one-time sign-in code: this PC's browser is signed in without the password */
        char k[64] = "";
        if (ui_call("signcode", k, sizeof k) && strlen(k) == 24) snprintf(url, sizeof url, "http://127.0.0.1:%d/k/%s", port, k);
        else snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
    }
    if (s_ui_cli) { char t[160]; snprintf(t, sizeof t, "  Opening %s\n", url); ui_append(t); }
    ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
}
/* ---- QR Code: the web page's address for a phone ---- */
static HWND s_qr;
static char s_qr_ips[8][16];
static int s_qr_n, s_qr_at;
static QrCode s_qr_code;
static char s_qr_url[96], s_qr_shown[64], s_qr_key[25], s_qr_last[64];
static DWORD s_qr_key_t;
static int ui_ip_rank(const char *ip)
{
    if (!strncmp(ip, "192.168.", 8) || !strncmp(ip, "10.", 3)) return 0;
    if (!strncmp(ip, "172.", 4)) { int b = atoi(ip + 4); if (b >= 16 && b <= 31) return 0; }
    if (!strncmp(ip, "100.", 4)) return 1;                       /* Tailscale */
    return 2;
}
static void ui_qr_addresses(void)
{
    static int wsa;
    char host[256];
    struct addrinfo hints, *res = NULL, *a;
    int i, j;
    if (!wsa) { WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd); wsa = 1; }
    s_qr_n = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (!gethostname(host, sizeof host) && !getaddrinfo(host, NULL, &hints, &res)) {
        for (a = res; a && s_qr_n < 8; a = a->ai_next) {
            uint8_t *ip = (uint8_t *)&((struct sockaddr_in *)a->ai_addr)->sin_addr;
            char s[16];
            if (ip[0] == 127 || (ip[0] == 169 && ip[1] == 254)) continue;
            snprintf(s, sizeof s, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
            for (i = 0; i < s_qr_n && strcmp(s_qr_ips[i], s); i++) {}
            if (i == s_qr_n) snprintf(s_qr_ips[s_qr_n++], 16, "%s", s);
        }
        freeaddrinfo(res);
    }
    for (i = 1; i < s_qr_n; i++)                                  /* the home network first, then Tailscale */
        for (j = i; j > 0 && ui_ip_rank(s_qr_ips[j]) < ui_ip_rank(s_qr_ips[j - 1]); j--) {
            char t[16];
            memcpy(t, s_qr_ips[j], 16); memcpy(s_qr_ips[j], s_qr_ips[j - 1], 16); memcpy(s_qr_ips[j - 1], t, 16);
        }
    if (!s_qr_n) { snprintf(s_qr_ips[0], 16, "127.0.0.1"); s_qr_n = 1; }
}
/* the code carries a one-time sign-in link (http://ip:port/k/<code>): scanning signs the phone in, no password.
 * A code works once and for 3 minutes; the window shows a fresh one when it is used or 2 minutes old. Without an
 * answer from the server it is the plain address (the page then asks for the password). */
static void ui_qr_make(void)
{
    int port = GetPrivateProfileIntA("web", "port", 8080, s_ini);
    snprintf(s_qr_shown, sizeof s_qr_shown, "http://%s:%d/", s_qr_ips[s_qr_at], port);
    if (s_qr_key[0]) snprintf(s_qr_url, sizeof s_qr_url, "http://%s:%d/k/%s", s_qr_ips[s_qr_at], port, s_qr_key);
    else snprintf(s_qr_url, sizeof s_qr_url, "%s", s_qr_shown);
    if (!qr_encode(s_qr_url, &s_qr_code)) s_qr_code.size = 0;
    if (s_qr) InvalidateRect(s_qr, NULL, TRUE);
}
static void ui_qr_new_key(void)
{
    char k[64] = "";
    s_qr_key[0] = 0;
    if (ui_call("signcode", k, sizeof k) && strlen(k) == 24) snprintf(s_qr_key, sizeof s_qr_key, "%s", k);
    s_qr_key_t = GetTickCount();
    ui_qr_make();
}
static void ui_qr_timer(void)
{
    char st[96] = "";
    if (!s_qr_key[0]) { ui_qr_new_key(); return; }   /* the server was not up yet: try again */
    {
        char line[64];
        snprintf(line, sizeof line, "signcheck %s", s_qr_key);
        if (!ui_call(line, st, sizeof st)) return;
    }
    if (!strncmp(st, "used ", 5)) {
        snprintf(s_qr_last, sizeof s_qr_last, "%s", st + 5);
        ui_qr_new_key();
    } else if (strcmp(st, "waiting") || GetTickCount() - s_qr_key_t > 120000) ui_qr_new_key();
}
/* The window, in the game's menu look (halo_ui.c): blue gradient, the ring header band, a chamfered "< address >"
 * row (click or Left/Right for the next address), the code on a white chamfered card with cyan corner brackets. */
static UiFonts s_qr_f;
static RECT s_qr_left, s_qr_right, s_qr_row;
static int s_qr_hover;
static float ui_qr_scale(void)
{
    HDC dc = GetDC(NULL);
    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(NULL, dc);
    return dpi / 96.0f;
}
static void ui_qr_step(int d)
{
    if (s_qr_n < 2) return;
    s_qr_at = (s_qr_at + d + s_qr_n) % s_qr_n;
    ui_qr_make();
}
static void ui_qr_bracket(HDC dc, int x, int y, int dx, int dy, int len, int w, COLORREF c)
{
    HBRUSH b = CreateSolidBrush(c);
    RECT h, v;
    SetRect(&h, dx > 0 ? x : x - len, dy > 0 ? y : y - w, dx > 0 ? x + len : x, dy > 0 ? y + w : y);
    SetRect(&v, dx > 0 ? x : x - w, dy > 0 ? y : y - len, dx > 0 ? x + w : x, dy > 0 ? y + len : y);
    FillRect(dc, &h, b);
    FillRect(dc, &v, b);
    DeleteObject(b);
}
static void ui_qr_paint(HWND h, HDC dc)
{
    const UiFonts *f = &s_qr_f;
    RECT r, band, card, t;
    int pad = ui_px(f, 22), y, mod, quiet = 4, cells, side, ox, oy, x, yy;
    char value[64], label[24];
    HBRUSH ink;
    GetClientRect(h, &r);
    ui_background(dc, &r);
    SetBkMode(dc, TRANSPARENT);
    SetRect(&band, r.left + ui_px(f, 10), r.top + ui_px(f, 12), r.right - ui_px(f, 10), r.top + ui_px(f, 70));
    ui_header(dc, f, &band, "SERVER ON A PHONE", NULL, 0, 0, 0, 0, NULL);
    y = band.bottom + ui_px(f, 18);
    {
        const char *kind = ui_ip_rank(s_qr_ips[s_qr_at]) == 0 ? "HOME NETWORK" : ui_ip_rank(s_qr_ips[s_qr_at]) == 1 ? "TAILSCALE" : "ADDRESS";
        if (s_qr_n > 1) snprintf(value, sizeof value, "%s", s_qr_ips[s_qr_at]);
        else snprintf(value, sizeof value, "%s   %s", kind, s_qr_ips[s_qr_at]);
        snprintf(label, sizeof label, "%s", kind);
    }
    SetRect(&s_qr_row, r.left + pad, y, r.right - pad, y + ui_px(f, 40));
    if (s_qr_n > 1)
        ui_option_row(dc, f, &s_qr_row, label, value, 1, s_qr_hover, &s_qr_left, &s_qr_right);
    else {
        ui_chamfer(dc, &s_qr_row, ui_px(f, 6), RGB(6, 24, 54), RGB(38, 92, 156));
        ui_text(dc, f->head, RGB(242, 246, 251), &s_qr_row, value, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SetRectEmpty(&s_qr_left); SetRectEmpty(&s_qr_right);
    }
    y = s_qr_row.bottom + ui_px(f, 22);
    /* the card: white (phones read dark on light best), chamfered, cyan-edged, with HUD corner brackets */
    side = r.right - r.left - pad * 2 - ui_px(f, 40);
    cells = (s_qr_code.size ? s_qr_code.size : 21) + quiet * 2;
    mod = side / cells;
    if (mod < 2) mod = 2;
    side = mod * cells;
    ox = (r.left + r.right - side) / 2;
    oy = y + ui_px(f, 6);
    SetRect(&card, ox - ui_px(f, 6), oy - ui_px(f, 6), ox + side + ui_px(f, 6), oy + side + ui_px(f, 6));
    {
        RECT glow = card;
        InflateRect(&glow, ui_px(f, 4), ui_px(f, 4));
        ui_chamfer(dc, &glow, ui_px(f, 18), RGB(12, 40, 80), RGB(26, 78, 140));
    }
    ui_chamfer(dc, &card, ui_px(f, 14), RGB(255, 255, 255), RGB(130, 206, 255));
    {
        int bl = ui_px(f, 26), bw = ui_px(f, 4) > 2 ? ui_px(f, 4) : 3, m = ui_px(f, 14);
        COLORREF c = RGB(130, 206, 255);
        ui_qr_bracket(dc, card.left - m, card.top - m, 1, 1, bl, bw, c);
        ui_qr_bracket(dc, card.right + m, card.top - m, -1, 1, bl, bw, c);
        ui_qr_bracket(dc, card.left - m, card.bottom + m, 1, -1, bl, bw, c);
        ui_qr_bracket(dc, card.right + m, card.bottom + m, -1, -1, bl, bw, c);
    }
    ink = CreateSolidBrush(RGB(3, 13, 32));        /* the menus' deepest blue: dark enough for any phone */
    for (yy = 0; yy < s_qr_code.size; yy++)
        for (x = 0; x < s_qr_code.size; x++)
            if (s_qr_code.m[yy][x]) {
                RECT c = { ox + (x + quiet) * mod, oy + (yy + quiet) * mod, ox + (x + quiet + 1) * mod, oy + (yy + quiet + 1) * mod };
                FillRect(dc, &c, ink);
            }
    DeleteObject(ink);
    y = card.bottom + ui_px(f, 30);
    SetRect(&t, r.left + pad, y, r.right - pad, y + ui_px(f, 24));
    ui_text(dc, f->head, RGB(130, 206, 255), &t, "SCAN TO OPEN THE SERVER PAGE", DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    OffsetRect(&t, 0, ui_px(f, 26));
    ui_text(dc, f->body, RGB(242, 246, 251), &t, s_qr_shown, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (s_qr_last[0]) {
        char done[96];
        OffsetRect(&t, 0, ui_px(f, 26));
        snprintf(done, sizeof done, "SIGNED IN: %s", s_qr_last);
        ui_text(dc, f->body, RGB(120, 230, 150), &t, done, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    SetRect(&t, r.left + pad, t.bottom + ui_px(f, 12), r.right - pad, r.bottom - ui_px(f, 10));
    {
        char fine[400];
        snprintf(fine, sizeof fine, "%s %s",
                 ui_ip_rank(s_qr_ips[s_qr_at]) == 1 ? "This is the Tailscale address: the phone needs Tailscale on."
                                                    : "The phone must be on the same network as this PC.",
                 s_qr_key[0] ? "Scanning signs the phone in with no password, and it stays signed in. The code works once and changes every 2 minutes."
                             : "The page asks for the password in " SRV_INI_TXT ".");
        ui_text(dc, f->fine, RGB(120, 150, 186), &t, fine, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    }
}
static LRESULT CALLBACK ui_qr_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps), mem;
        RECT r;
        HBITMAP bm;
        GetClientRect(h, &r);
        mem = CreateCompatibleDC(dc);                  /* drawn off screen: no flicker */
        bm = CreateCompatibleBitmap(dc, r.right, r.bottom);
        SelectObject(mem, bm);
        ui_qr_paint(h, mem);
        BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
        DeleteDC(mem);
        DeleteObject(bm);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        int hv = PtInRect(&s_qr_row, p);
        if (hv != s_qr_hover) { s_qr_hover = hv; InvalidateRect(h, &s_qr_row, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        if (PtInRect(&s_qr_left, p)) ui_qr_step(-1);
        else if (PtInRect(&s_qr_row, p)) ui_qr_step(1);
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_LEFT) ui_qr_step(-1);
        else if (w == VK_RIGHT || w == VK_SPACE || w == VK_TAB) ui_qr_step(1);
        else if (w == VK_ESCAPE) DestroyWindow(h);
        return 0;
    case WM_TIMER: ui_qr_timer(); return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: KillTimer(h, 1); s_qr = NULL; s_qr_last[0] = 0; ui_fonts_free(&s_qr_f); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void ui_qr_show(void)
{
    char pw[8] = "";
    WNDCLASSW wc;
    float sc;
    GetPrivateProfileStringA("web", "password", "", pw, sizeof pw, s_ini);
    if (!GetPrivateProfileIntA("web", "enabled", 1, s_ini) || !pw[0]) { ui_web(); return; }   /* says how to turn it on */
    if (s_qr) { ShowWindow(s_qr, SW_SHOW); SetForegroundWindow(s_qr); return; }
    ui_qr_addresses();
    s_qr_at = 0;
    sc = ui_qr_scale();
    ui_fonts_make(&s_qr_f, sc);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = ui_qr_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hIcon = s_ui_icon_big;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"H2ServerQR";
    RegisterClassW(&wc);
    {
        RECT r = { 0, 0, (LONG)(440 * sc), (LONG)(690 * sc) };
        AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE);
        s_qr = CreateWindowExW(0, wc.lpszClassName, L"Halo 2 server - QR code", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                               CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    }
    if (s_ui_icon) SendMessageW(s_qr, WM_SETICON, ICON_SMALL, (LPARAM)s_ui_icon);
    ui_qr_new_key();
    SetTimer(s_qr, 1, 2000, NULL);
    ShowWindow(s_qr, SW_SHOW);
    SetForegroundWindow(s_qr);
}

static void ui_quit(HWND owner)
{
    if (s_ui_cli) { ui_append("Stopping the server...\n"); PostMessageA(s_ui_frame, WM_CLOSE, 0, 0); return; }
    if (MessageBoxA(owner, "Stop the server? Anyone in the lobby or a match is dropped.", "Halo 2 server",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND) != IDYES) return;
    if (s_con) ShowWindow(s_con, SW_HIDE);
    PostMessageA(s_ui_frame, WM_CLOSE, 0, 0);
}
/* a new copy of the server (the same exe and command line) that waits for this one to end (main.c,
 * H2_RESTART_WAIT), then this one stops as Quit does */
static void ui_restart(void)
{
    char exe[MAX_PATH], w[24];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char *cmd;
    BOOL ok = FALSE;
    if (getenv("H2_CLI_PARENT")) {
        /* under h2server.exe (the terminal): it starts the server again itself once this one ends, in the same
         * terminal. A copy started from here had no terminal and h2server.exe said "stopped" (2026-12-09 test). */
        char flag[MAX_PATH];
        FILE *ff;
        snprintf(flag, sizeof flag, "%s\\%s\\restart.flag", s_dir, h2_data_name());
        ff = fopen(flag, "w");
        if (!ff) { ui_append("Restart: could not write server\\restart.flag: the server keeps running.\n"); return; }
        fclose(ff);
        ui_append("Restarting the server...\n");
        PostMessageA(s_ui_frame, WM_CLOSE, 0, 0);
        return;
    }
    cmd = _strdup(GetCommandLineA());
    if (cmd && GetModuleFileNameA(NULL, exe, sizeof exe)) {
        snprintf(w, sizeof w, "%lu", (unsigned long)GetCurrentProcessId());
        SetEnvironmentVariableA("H2_RESTART_WAIT", w);
        SetEnvironmentVariableA("H2_FRAME_HWND", NULL);
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        ok = CreateProcessA(exe, cmd, NULL, NULL, FALSE, CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si, &pi);
        if (!ok) ok = CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
        SetEnvironmentVariableA("H2_RESTART_WAIT", NULL);
        if (ok) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    }
    free(cmd);
    if (!ok) { ui_append("Restart: could not start a new copy of the server: it keeps running.\n"); return; }
    ui_append("Restarting the server...\n");
    if (s_con && !s_ui_cli) ShowWindow(s_con, SW_HIDE);
    PostMessageA(s_ui_frame, WM_CLOSE, 0, 0);
}
static void ui_run_line(char *typed);
static void ui_send(void)
{
    WCHAR win[256];
    char typed[256];
    GetWindowTextW(s_con_in, win, 256);
    WideCharToMultiByte(CP_UTF8, 0, win, -1, typed, sizeof typed, NULL, NULL);
    SetWindowTextW(s_con_in, L"");
    ui_run_line(typed);
}
/* one typed line, from the console window or the terminal (-cli) */
static void ui_run_line(char *typed)
{
    char line[384];
    static char reply[65536];
    char *ask, *p;
    trim(typed);
    if (s_ui_prefix[0] && !typed[0]) { ui_append("  (cancelled)\n"); s_ui_prefix[0] = 0; ui_set_ask(NULL); return; }
    if (!typed[0]) return;
    snprintf(line, sizeof line, "%s%s", s_ui_prefix, typed);
    s_ui_prefix[0] = 0;
    if (s_ui_hist_n == 0 || strcmp(s_ui_hist[(s_ui_hist_n - 1) % 32], line)) {
        snprintf(s_ui_hist[s_ui_hist_n % 32], sizeof s_ui_hist[0], "%s", line);
        s_ui_hist_n++;
    }
    s_ui_hist_at = s_ui_hist_n;
    if (!s_ui_cli) { char echo[420]; snprintf(echo, sizeof echo, "> %s\n", line); ui_append(echo); }   /* a terminal shows it already */
    if (!_stricmp(line, "clear") || !_stricmp(line, "cls")) {
        if (s_ui_cli) ui_append("\x1b[2J\x1b[3J\x1b[H");
        else SetWindowTextW(s_con_log, L"");
        ui_set_ask(NULL);
        return;
    }
    if (!_stricmp(line, "web") || !_stricmp(line, "ui")) { ui_web(); ui_set_ask(NULL); return; }
    if (!_stricmp(line, "qr")) { ui_qr_show(); ui_set_ask(NULL); return; }
    if (!_stricmp(line, "quit") || !_stricmp(line, "exit") || !_stricmp(line, "stop")) { ui_set_ask(NULL); ui_quit(s_con); return; }
    if (!ui_call(line, reply, sizeof reply)) { ui_append("  The server isn't answering (still starting, or stopped).\n"); ui_set_ask(NULL); return; }
    ask = NULL;
    for (p = reply; *p; ) {                      /* pull out the "\x01prefix\x02question" line */
        char *nl = strchr(p, '\n');
        if (*p == '\x01') {
            char *q = strchr(p, '\x02');
            if (nl) *nl = 0;
            if (q) { *q = 0; snprintf(s_ui_prefix, sizeof s_ui_prefix, "%s", p + 1); ask = q + 1; }
            if (nl) memmove(p, nl + 1, strlen(nl + 1) + 1); else *p = 0;
            continue;
        }
        p = nl ? nl + 1 : p + strlen(p);
    }
    ui_append(reply);
    ui_set_ask(ask);
}
static LRESULT CALLBACK ui_in_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN) {
        if (w == VK_RETURN) { PostMessageA(s_con, UI_SEND, 0, 0); return 0; }
        if (w == VK_ESCAPE) { SetWindowTextW(h, L""); if (s_ui_prefix[0]) { s_ui_prefix[0] = 0; ui_append("  (cancelled)\n"); ui_set_ask(NULL); } return 0; }
        if ((w == VK_UP || w == VK_DOWN) && s_ui_hist_n) {
            int lo = s_ui_hist_n > 32 ? s_ui_hist_n - 32 : 0;
            s_ui_hist_at += w == VK_UP ? -1 : 1;
            if (s_ui_hist_at < lo) s_ui_hist_at = lo;
            if (s_ui_hist_at >= s_ui_hist_n) { s_ui_hist_at = s_ui_hist_n; SetWindowTextW(h, L""); return 0; }
            { WCHAR *t = ui_wide(s_ui_hist[s_ui_hist_at % 32]); if (t) { SetWindowTextW(h, t); free(t); } }
            SendMessageW(h, EM_SETSEL, 0x7FFF, 0x7FFF);
            return 0;
        }
    }
    if (m == WM_CHAR && (w == '\r' || w == 27)) return 0;   /* no beep */
    return CallWindowProcW(s_ui_in_proc, h, m, w, l);
}
static void ui_layout(void)
{
    RECT r;
    int pad = 6, row, bw;
    TEXTMETRICW tm;
    HDC dc;
    if (!s_con) return;
    dc = GetDC(s_con); SelectObject(dc, s_ui_font); GetTextMetricsW(dc, &tm); ReleaseDC(s_con, dc);
    row = tm.tmHeight + 10;
    bw = tm.tmAveCharWidth * 10;
    GetClientRect(s_con, &r);
    MoveWindow(s_con_log, 0, 0, r.right, r.bottom - row * 2 - pad, TRUE);
    MoveWindow(s_con_ask, pad, r.bottom - row * 2 - pad / 2, r.right - pad * 2, row - 4, TRUE);
    MoveWindow(s_con_in, pad, r.bottom - row - pad / 2, r.right - bw - pad * 3, row - 2, TRUE);
    MoveWindow(s_con_send, r.right - bw - pad, r.bottom - row - pad / 2, bw, row - 2, TRUE);
}
static LRESULT CALLBACK ui_con_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_SIZE: ui_layout(); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)l)->ptMinTrackSize.x = 420; ((MINMAXINFO *)l)->ptMinTrackSize.y = 240; return 0;
    case WM_SETFOCUS: SetFocus(s_con_in); return 0;
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE) SetFocus(s_con_in); return 0;
    case WM_COMMAND: if (LOWORD(w) == UI_ID_SEND) { ui_send(); SetFocus(s_con_in); } return 0;
    case UI_SEND: ui_send(); return 0;
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)w, RGB(235, 235, 235)); SetBkColor((HDC)w, RGB(32, 32, 32));
        return (LRESULT)s_ui_bg_in;
    case WM_CTLCOLORSTATIC:
        SetTextColor((HDC)w, (HWND)l == s_con_ask ? RGB(120, 200, 255) : RGB(204, 204, 204));
        SetBkColor((HDC)w, RGB(12, 12, 12));
        return (LRESULT)s_ui_bg;
    case WM_CLOSE: ShowWindow(h, SW_HIDE); return 0;          /* the server keeps running: the tray icon brings it back */
    }
    return DefWindowProcW(h, m, w, l);
}
static void ui_console_show(void)
{
    if (!s_con) {
        WNDCLASSW wc;
        HDC dc = GetDC(NULL);
        int dpi = GetDeviceCaps(dc, LOGPIXELSY);
        ReleaseDC(NULL, dc);
        memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = ui_con_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hIcon = s_ui_icon_big;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = s_ui_bg;
        wc.lpszClassName = L"H2ServerConsole";
        RegisterClassW(&wc);
        s_ui_font = CreateFontW(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                                FIXED_PITCH | FF_MODERN, L"Consolas");
        s_con = CreateWindowExW(0, wc.lpszClassName, L"Halo 2 server - console", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(900, dpi, 96), MulDiv(540, dpi, 96), NULL, NULL, wc.hInstance, NULL);
        s_con_log = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_NOHIDESEL,
                                    0, 0, 10, 10, s_con, (HMENU)(INT_PTR)UI_ID_LOG, wc.hInstance, NULL);
        s_con_ask = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_NOPREFIX,
                                    0, 0, 10, 10, s_con, (HMENU)(INT_PTR)UI_ID_ASK, wc.hInstance, NULL);
        s_con_in = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                   0, 0, 10, 10, s_con, (HMENU)(INT_PTR)UI_ID_IN, wc.hInstance, NULL);
        s_con_send = CreateWindowExW(0, L"BUTTON", L"Send", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                     0, 0, 10, 10, s_con, (HMENU)(INT_PTR)UI_ID_SEND, wc.hInstance, NULL);
        SendMessageW(s_con_log, WM_SETFONT, (WPARAM)s_ui_font, FALSE);
        SendMessageW(s_con_ask, WM_SETFONT, (WPARAM)s_ui_font, FALSE);
        SendMessageW(s_con_in, WM_SETFONT, (WPARAM)s_ui_font, FALSE);
        SendMessageW(s_con_send, WM_SETFONT, (WPARAM)s_ui_font, FALSE);
        SendMessageW(s_con_log, EM_SETLIMITTEXT, 0, 0);
        SendMessageW(s_con_in, EM_SETLIMITTEXT, 200, 0);
        s_ui_in_proc = (WNDPROC)SetWindowLongPtrW(s_con_in, GWLP_WNDPROC, (LONG_PTR)ui_in_proc);
        SendMessageW(s_con, WM_SETICON, ICON_SMALL, (LPARAM)s_ui_icon);
        SendMessageW(s_con, WM_SETICON, ICON_BIG, (LPARAM)s_ui_icon_big);
        ui_layout();
        ui_set_ask(NULL);
        ui_append("Halo 2 Recomp dedicated server. Closing this window keeps the server running; quit from the tray icon or type quit.\n\n");
        ui_tail(1);
    }
    ShowWindow(s_con, IsIconic(s_con) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(s_con);
    SetFocus(s_con_in);
}
static void ui_tray(DWORD what, const char *tip)
{
    NOTIFYICONDATAW nd;
    memset(&nd, 0, sizeof nd);
    nd.cbSize = sizeof nd;
    nd.hWnd = s_ui_frame;
    nd.uID = 1;
    nd.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nd.uCallbackMessage = UI_TRAY_MSG;
    nd.hIcon = s_ui_icon;
    {
        char t[128];
        WCHAR *w;
        snprintf(t, sizeof t, "Halo 2 server%s%s", tip && *tip ? "\n" : "", tip ? tip : "");
        if ((w = ui_wide(t)) != NULL) { wcsncpy(nd.szTip, w, 127); free(w); }
    }
    if (what == NIM_ADD) {
        nd.uFlags |= NIF_INFO;
        wcscpy(nd.szInfoTitle, L"Halo 2 server is running");
        wcscpy(nd.szInfo, L"Right-click this icon for the web page, the console, or to quit.");
        nd.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
    }
    Shell_NotifyIconW(what, &nd);
    if (what == NIM_ADD) { nd.uVersion = NOTIFYICON_VERSION_4; Shell_NotifyIconW(NIM_SETVERSION, &nd); }
}
/* ---- the server's name: asked at the first start (before the game starts), and from the tray's Server Name ----
 * A Halo-styled window with one edit box; OK (or Enter) saves [server] name=; closing it the first time saves the
 * default, so the question comes once. */
#define UI_NAME_DEFAULT "Halo 2 Server"
static HWND s_nm, s_nm_edit;
static UiFonts s_nm_f;
static RECT s_nm_ok;
static int s_nm_hover, s_nm_first, s_nm_done;
static char s_nm_err[96];
static HBRUSH s_nm_edit_bg;
static int ui_name_save(void)
{
    WCHAR w[64];
    char a[64];
    const char *err;
    int i, o = 0;
    GetWindowTextW(s_nm_edit, w, 64);
    for (i = 0; w[i] && o < 63; i++) if (w[i] < 128) a[o++] = (char)w[i];
    a[o] = 0;
    if (s_nm_first) err = srv_set_name(0, a[0] ? a : UI_NAME_DEFAULT, "first start");
    else err = srv_set_name(0, a, "tray");
    if (err) { snprintf(s_nm_err, sizeof s_nm_err, "Not saved: %s.", err); InvalidateRect(s_nm, NULL, FALSE); return 0; }
    return 1;
}
/* an edit box placed by its window's WM_PAINT: on the first paint it moves from its 10x10 start (the name window's
 * first start showed only the last letter, selected, 2026-12-14): when it actually moves, scroll its text back to
 * the start and repaint it */
static void ui_place_edit(HWND e, int x, int y, int w, int h)
{
    RECT cur;
    POINT p;
    GetWindowRect(e, &cur);
    p.x = cur.left; p.y = cur.top;
    ScreenToClient(GetParent(e), &p);
    if (p.x == x && p.y == y && cur.right - cur.left == w && cur.bottom - cur.top == h) return;
    MoveWindow(e, x, y, w, h, TRUE);
    {   /* its text was set (and selected) while it was 10 pixels wide: that scrolled it to its last letter, and a
         * wider box keeps the scroll. Back to the start, then the same selection (it fits now, so no scroll). */
        DWORD s0 = 0, s1 = 0;
        SendMessageW(e, EM_GETSEL, (WPARAM)&s0, (LPARAM)&s1);
        SendMessageW(e, EM_SETSEL, 0, 0);
        SendMessageW(e, EM_SCROLLCARET, 0, 0);
        SendMessageW(e, EM_SETSEL, s0, s1);
    }
    RedrawWindow(e, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_UPDATENOW);
}
static void ui_name_paint(HWND h, HDC dc)
{
    const UiFonts *f = &s_nm_f;
    RECT r, band, t, box;
    int pad = ui_px(f, 26), y;
    GetClientRect(h, &r);
    ui_background(dc, &r);
    SetBkMode(dc, TRANSPARENT);
    SetRect(&band, r.left + ui_px(f, 10), r.top + ui_px(f, 12), r.right - ui_px(f, 10), r.top + ui_px(f, 70));
    ui_header(dc, f, &band, "NAME YOUR SERVER", NULL, 0, 0, 0, 0, NULL);
    y = band.bottom + ui_px(f, 16);
    SetRect(&t, r.left + pad, y, r.right - pad, y + ui_px(f, 48));
    ui_text(dc, f->body, RGB(242, 246, 251), &t,
            "Players see this name in the System Link game list. Up to 15 letters, numbers or spaces.",
            DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    y = t.bottom + ui_px(f, 12);
    SetRect(&box, r.left + pad, y, r.right - pad, y + ui_px(f, 44));
    ui_chamfer(dc, &box, ui_px(f, 6), RGB(6, 24, 54), RGB(38, 92, 156));
    y = box.bottom + ui_px(f, 10);
    SetRect(&t, r.left + pad, y, r.right - pad, y + ui_px(f, 22));
    if (s_nm_err[0]) ui_text(dc, f->fine, RGB(255, 120, 110), &t, s_nm_err, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    else ui_text(dc, f->fine, RGB(120, 150, 186), &t,
                 s_nm_first ? "You can change it later: tray icon > Server Name, or the web page's Server card."
                            : "Used from the next server start (quit and start it again).",
                 DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    SetRect(&s_nm_ok, r.right - pad - ui_px(f, 150), r.bottom - ui_px(f, 62), r.right - pad, r.bottom - ui_px(f, 22));
    ui_button(dc, f, &s_nm_ok, "OK", 1, s_nm_hover);
    /* the edit box sits inside the chamfered box */
    ui_place_edit(s_nm_edit, box.left + ui_px(f, 14), box.top + ui_px(f, 10), box.right - box.left - ui_px(f, 28),
                  box.bottom - box.top - ui_px(f, 18));
}
static WNDPROC s_nm_edit_old;
static LRESULT CALLBACK ui_name_edit_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && w == VK_RETURN) { if (ui_name_save()) DestroyWindow(s_nm); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { PostMessageW(s_nm, WM_CLOSE, 0, 0); return 0; }
    if (m == WM_CHAR && (w == '\r' || w == 27 || w == '|' || w == '"')) return 0;
    return CallWindowProcW(s_nm_edit_old, h, m, w, l);
}
static LRESULT CALLBACK ui_name_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps), mem;
        RECT r;
        HBITMAP bm;
        GetClientRect(h, &r);
        mem = CreateCompatibleDC(dc);
        bm = CreateCompatibleBitmap(dc, r.right, r.bottom);
        SelectObject(mem, bm);
        ui_name_paint(h, mem);
        BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
        DeleteDC(mem);
        DeleteObject(bm);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)w, RGB(242, 246, 251));
        SetBkColor((HDC)w, RGB(6, 24, 54));
        return (LRESULT)s_nm_edit_bg;
    case WM_MOUSEMOVE: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        int hv = PtInRect(&s_nm_ok, p);
        if (hv != s_nm_hover) { s_nm_hover = hv; InvalidateRect(h, &s_nm_ok, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        if (PtInRect(&s_nm_ok, p) && ui_name_save()) DestroyWindow(h);
        else SetFocus(s_nm_edit);
        return 0;
    }
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE) SetFocus(s_nm_edit); return 0;
    case WM_CLOSE:
        /* the first start: closing keeps the default name, so the question isn't asked again */
        if (s_nm_first) { SetWindowTextW(s_nm_edit, L""); ui_name_save(); }
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        s_nm = NULL; s_nm_done = 1;
        ui_fonts_free(&s_nm_f);
        if (s_nm_edit_bg) { DeleteObject(s_nm_edit_bg); s_nm_edit_bg = NULL; }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
/* first: the frame's first start (modal: the game starts after it closes) */
static void ui_name_show(int first)
{
    WNDCLASSW wc;
    float sc;
    char cur[20];
    WCHAR wcur[20];
    int i;
    if (s_nm) { ShowWindow(s_nm, SW_SHOW); SetForegroundWindow(s_nm); return; }
    s_nm_first = first; s_nm_done = 0; s_nm_err[0] = 0; s_nm_hover = 0;
    sc = ui_qr_scale();
    ui_fonts_make(&s_nm_f, sc);
    s_nm_edit_bg = CreateSolidBrush(RGB(6, 24, 54));
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = ui_name_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hIcon = s_ui_icon_big;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"H2ServerName";
    RegisterClassW(&wc);
    {
        RECT r = { 0, 0, (LONG)(520 * sc), (LONG)(330 * sc) };
        AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE);
        s_nm = CreateWindowExW(first ? WS_EX_TOPMOST : 0, wc.lpszClassName, L"Halo 2 server - name",
                               WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    }
    if (!s_nm) { ui_fonts_free(&s_nm_f); return; }
    if (s_ui_icon) SendMessageW(s_nm, WM_SETICON, ICON_SMALL, (LPARAM)s_ui_icon);
    s_nm_edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, s_nm,
                                (HMENU)(INT_PTR)UI_ID_NAME_ED, wc.hInstance, NULL);
    SendMessageW(s_nm_edit, WM_SETFONT, (WPARAM)s_nm_f.head, TRUE);
    SendMessageW(s_nm_edit, EM_SETLIMITTEXT, 15, 0);
    s_nm_edit_old = (WNDPROC)SetWindowLongPtrW(s_nm_edit, GWLP_WNDPROC, (LONG_PTR)ui_name_edit_proc);
    srv_name_get("name", cur, sizeof cur);
    if (!cur[0]) snprintf(cur, sizeof cur, "%s", UI_NAME_DEFAULT);
    for (i = 0; cur[i] && i < 19; i++) wcur[i] = (WCHAR)(unsigned char)cur[i];
    wcur[i] = 0;
    SetWindowTextW(s_nm_edit, wcur);
    SendMessageW(s_nm_edit, EM_SETSEL, 0, -1);
    ShowWindow(s_nm, SW_SHOW);
    SetForegroundWindow(s_nm);
    SetFocus(s_nm_edit);
    if (first) {
        MSG msg;
        while (!s_nm_done && GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
}

/* ---- Open UI (Create Password to Enable): the web page's password (user, 2026-12-14: as the Linux tray) ----
 * Two password boxes; OK saves it in server.ini through the game process (h2_server_web_set_password), which turns
 * the web page on at once, then the page opens in the browser, signed in. */
static HWND s_pw, s_pw_e1, s_pw_e2;
static UiFonts s_pw_f;
static RECT s_pw_ok, s_pw_b1, s_pw_b2;
static int s_pw_hover;
static char s_pw_err[96];
static HBRUSH s_pw_edit_bg;
static WNDPROC s_pw_edit_old;
static int ui_pw_save(void)
{
    WCHAR w1[130], w2[130];
    char msg[160], r[16] = "";
    int i, n;
    s_pw_err[0] = 0;
    GetWindowTextW(s_pw_e1, w1, 130);
    GetWindowTextW(s_pw_e2, w2, 130);
    n = (int)wcslen(w1);
    if (!n) snprintf(s_pw_err, sizeof s_pw_err, "Type a password.");
    else if (wcscmp(w1, w2)) snprintf(s_pw_err, sizeof s_pw_err, "The two passwords are not the same. Try again.");
    else if (n > 120) snprintf(s_pw_err, sizeof s_pw_err, "Too long: up to 120 characters.");
    else {
        for (i = 0; i < n && w1[i] >= 32 && w1[i] < 127; i++) ;
        if (i < n) snprintf(s_pw_err, sizeof s_pw_err, "Use letters, numbers and symbols on the keyboard only.");
        else {
            memcpy(msg, "\x01webpw\x02", 7);
            for (i = 0; i < n; i++) msg[7 + i] = (char)w1[i];
            msg[7 + n] = 0;
            if (!ui_call(msg, r, sizeof r)) snprintf(s_pw_err, sizeof s_pw_err, "The server is not answering. Try again in a moment.");
            else if (strcmp(r, "ok")) snprintf(s_pw_err, sizeof s_pw_err, "That password cannot be used. Try another one.");
            SecureZeroMemory(msg, sizeof msg);
        }
    }
    SecureZeroMemory(w1, sizeof w1);
    SecureZeroMemory(w2, sizeof w2);
    if (!s_pw_err[0] && !strcmp(r, "ok")) return 1;
    InvalidateRect(s_pw, NULL, FALSE);
    return 0;
}
static void ui_pw_done(void)
{
    DestroyWindow(s_pw);
    Sleep(500);                         /* the page's listener starts */
    ui_web();
}
static void ui_pw_paint(HWND h, HDC dc)
{
    const UiFonts *f = &s_pw_f;
    RECT r, band, t;
    int pad = ui_px(f, 26), y;
    GetClientRect(h, &r);
    ui_background(dc, &r);
    SetBkMode(dc, TRANSPARENT);
    SetRect(&band, r.left + ui_px(f, 10), r.top + ui_px(f, 12), r.right - ui_px(f, 10), r.top + ui_px(f, 70));
    ui_header(dc, f, &band, "WEB PAGE PASSWORD", NULL, 0, 0, 0, 0, NULL);
    y = band.bottom + ui_px(f, 16);
    SetRect(&t, r.left + pad, y, r.right - pad, y + ui_px(f, 48));
    ui_text(dc, f->body, RGB(242, 246, 251), &t,
            "Create a password for the server's web page. You use it to sign in from a browser on this PC or another one on your network.",
            DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    y = t.bottom + ui_px(f, 12);
    SetRect(&s_pw_b1, r.left + pad, y, r.right - pad, y + ui_px(f, 44));
    ui_chamfer(dc, &s_pw_b1, ui_px(f, 6), RGB(6, 24, 54), RGB(38, 92, 156));
    y = s_pw_b1.bottom + ui_px(f, 8);
    SetRect(&t, r.left + pad, y, r.right - pad, y + ui_px(f, 20));
    ui_text(dc, f->fine, RGB(120, 150, 186), &t, "Password again:", DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    y = t.bottom + ui_px(f, 4);
    SetRect(&s_pw_b2, r.left + pad, y, r.right - pad, y + ui_px(f, 44));
    ui_chamfer(dc, &s_pw_b2, ui_px(f, 6), RGB(6, 24, 54), RGB(38, 92, 156));
    y = s_pw_b2.bottom + ui_px(f, 10);
    SetRect(&t, r.left + pad, y, r.right - pad, y + ui_px(f, 22));
    if (s_pw_err[0]) ui_text(dc, f->fine, RGB(255, 120, 110), &t, s_pw_err, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    else ui_text(dc, f->fine, RGB(120, 150, 186), &t, "Saved in server\\server.ini. The web page turns on right away.",
                 DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    SetRect(&s_pw_ok, r.right - pad - ui_px(f, 150), r.bottom - ui_px(f, 62), r.right - pad, r.bottom - ui_px(f, 22));
    ui_button(dc, f, &s_pw_ok, "OK", 1, s_pw_hover);
    ui_place_edit(s_pw_e1, s_pw_b1.left + ui_px(f, 14), s_pw_b1.top + ui_px(f, 10), s_pw_b1.right - s_pw_b1.left - ui_px(f, 28),
                  s_pw_b1.bottom - s_pw_b1.top - ui_px(f, 18));
    ui_place_edit(s_pw_e2, s_pw_b2.left + ui_px(f, 14), s_pw_b2.top + ui_px(f, 10), s_pw_b2.right - s_pw_b2.left - ui_px(f, 28),
                  s_pw_b2.bottom - s_pw_b2.top - ui_px(f, 18));
}
static LRESULT CALLBACK ui_pw_edit_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && w == VK_RETURN) {
        if (h == s_pw_e1) SetFocus(s_pw_e2);
        else if (ui_pw_save()) ui_pw_done();
        return 0;
    }
    if (m == WM_KEYDOWN && w == VK_TAB) { SetFocus(h == s_pw_e1 ? s_pw_e2 : s_pw_e1); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { PostMessageW(s_pw, WM_CLOSE, 0, 0); return 0; }
    if (m == WM_CHAR && (w == '\r' || w == 27 || w == '\t')) return 0;
    return CallWindowProcW(s_pw_edit_old, h, m, w, l);
}
static LRESULT CALLBACK ui_pw_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps), mem;
        RECT r;
        HBITMAP bm;
        GetClientRect(h, &r);
        mem = CreateCompatibleDC(dc);
        bm = CreateCompatibleBitmap(dc, r.right, r.bottom);
        SelectObject(mem, bm);
        ui_pw_paint(h, mem);
        BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
        DeleteDC(mem);
        DeleteObject(bm);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)w, RGB(242, 246, 251));
        SetBkColor((HDC)w, RGB(6, 24, 54));
        return (LRESULT)s_pw_edit_bg;
    case WM_MOUSEMOVE: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        int hv = PtInRect(&s_pw_ok, p);
        if (hv != s_pw_hover) { s_pw_hover = hv; InvalidateRect(h, &s_pw_ok, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        if (PtInRect(&s_pw_ok, p)) { if (ui_pw_save()) ui_pw_done(); }
        else SetFocus(PtInRect(&s_pw_b2, p) ? s_pw_e2 : s_pw_e1);
        return 0;
    }
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE) SetFocus(s_pw_e1); return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY:
        s_pw = NULL;
        ui_fonts_free(&s_pw_f);
        if (s_pw_edit_bg) { DeleteObject(s_pw_edit_bg); s_pw_edit_bg = NULL; }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void ui_pw_show(void)
{
    WNDCLASSW wc;
    float sc;
    if (s_pw) { ShowWindow(s_pw, SW_SHOW); SetForegroundWindow(s_pw); return; }
    s_pw_err[0] = 0; s_pw_hover = 0;
    sc = ui_qr_scale();
    ui_fonts_make(&s_pw_f, sc);
    s_pw_edit_bg = CreateSolidBrush(RGB(6, 24, 54));
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = ui_pw_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hIcon = s_ui_icon_big;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"H2ServerWebPw";
    RegisterClassW(&wc);
    {
        RECT r = { 0, 0, (LONG)(520 * sc), (LONG)(400 * sc) };
        AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE);
        s_pw = CreateWindowExW(0, wc.lpszClassName, L"Halo 2 server - web page password",
                               WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    }
    if (!s_pw) { ui_fonts_free(&s_pw_f); return; }
    if (s_ui_icon) SendMessageW(s_pw, WM_SETICON, ICON_SMALL, (LPARAM)s_ui_icon);
    s_pw_e1 = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_PASSWORD, 0, 0, 10, 10, s_pw,
                              NULL, wc.hInstance, NULL);
    s_pw_e2 = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_PASSWORD, 0, 0, 10, 10, s_pw,
                              NULL, wc.hInstance, NULL);
    SendMessageW(s_pw_e1, WM_SETFONT, (WPARAM)s_pw_f.head, TRUE);
    SendMessageW(s_pw_e2, WM_SETFONT, (WPARAM)s_pw_f.head, TRUE);
    SendMessageW(s_pw_e1, EM_SETLIMITTEXT, 120, 0);
    SendMessageW(s_pw_e2, EM_SETLIMITTEXT, 120, 0);
    s_pw_edit_old = (WNDPROC)SetWindowLongPtrW(s_pw_e1, GWLP_WNDPROC, (LONG_PTR)ui_pw_edit_proc);
    SetWindowLongPtrW(s_pw_e2, GWLP_WNDPROC, (LONG_PTR)ui_pw_edit_proc);
    ShowWindow(s_pw, SW_SHOW);
    SetForegroundWindow(s_pw);
    SetFocus(s_pw_e1);
}

static void ui_menu(int x, int y)
{
    HMENU m = CreatePopupMenu();
    char pw[8] = "";
    int web;
    GetPrivateProfileStringA("web", "password", "", pw, sizeof pw, s_ini);
    web = GetPrivateProfileIntA("web", "enabled", 1, s_ini) && pw[0];
    {   /* the server's state first, greyed, as the Linux tray's menu (and this icon's tooltip) */
        char tip[200], line[240];
        WCHAR *wl;
        if (!ui_call("tip", tip, sizeof tip) || !tip[0]) snprintf(tip, sizeof tip, "starting");
        tip[strcspn(tip, "\r\n")] = 0;
        snprintf(line, sizeof line, "Halo 2 server: %s", tip);
        if ((wl = ui_wide(line)) != NULL) { AppendMenuW(m, MF_STRING | MF_GRAYED, 0, wl); free(wl); }
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    }
    AppendMenuW(m, MF_STRING, UI_ID_OPEN, web ? L"Open UI" : L"Open UI (Create Password to Enable)");
    AppendMenuW(m, MF_STRING, UI_ID_QR, L"QR Code");
    AppendMenuW(m, MF_STRING, UI_ID_CONSOLE, L"Console");
    AppendMenuW(m, MF_STRING, UI_ID_NAME, L"Server Name");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, UI_ID_QUIT, L"Quit");
    SetMenuDefaultItem(m, UI_ID_CONSOLE, FALSE);
    SetForegroundWindow(s_ui_frame);
    switch (TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, x, y, 0, s_ui_frame, NULL)) {
    case UI_ID_OPEN: ui_web(); break;
    case UI_ID_QR: ui_qr_show(); break;
    case UI_ID_CONSOLE: ui_console_show(); break;
    case UI_ID_NAME: ui_name_show(0); break;
    case UI_ID_QUIT: ui_quit(NULL); break;
    }
    PostMessageA(s_ui_frame, WM_NULL, 0, 0);
    DestroyMenu(m);
}

#endif /* !H2_LINUX_SERVER: the tray (part 1) */

/* the log writer's network and crash lines ([NVNET] link, peers, Tailscale, XLink Kai, xemu; [NAT]) into
 * data\logs\server.log, so the console shows them with the server's own lines */
static void server_net_line(const char *line, size_t n)
{
    char out[600], p[MAX_PATH];
    SYSTEMTIME t;
    size_t i = 0, o = 0;
    FILE *f;
    static const char *const skip[] = { "[NVNET] tx", "[NVNET] rx", "[NVNET] delivered", "[NVNET] w ", "[NVNET] undecoded" };
    int k;
    while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
    for (k = 0; k < (int)(sizeof skip / sizeof skip[0]); k++)           /* the driver's per-frame traces */
        if (n - i >= strlen(skip[k]) && !memcmp(line + i, skip[k], strlen(skip[k]))) return;
    if (n - i > 9 && !memcmp(line + i, "[NVNET] ", 8) && line[i + 8] >= '0' && line[i + 8] <= '9') return;   /* its counters */
    GetLocalTime(&t);
    o = (size_t)snprintf(out, sizeof out, "%02u:%02u:%02u ", t.wHour, t.wMinute, t.wSecond);
    if (n - i >= 8 && !memcmp(line + i, "[NVNET] ", 8)) { memcpy(out + o, "net: ", 5); o += 5; i += 8; }
    else if (n - i >= 6 && !memcmp(line + i, "[NAT] ", 6)) { memcpy(out + o, "nat: ", 5); o += 5; i += 6; }
    while (i < n && o < sizeof out - 2 && line[i] != '\r' && line[i] != '\n') out[o++] = line[i++];
    out[o++] = '\n';
    out[o] = 0;
    snprintf(p, sizeof p, "%s\\%s\\logs\\server.log", s_dir, h2_data_name());
    if ((f = fopen(p, "a")) != NULL) { fputs(out, f); fclose(f); }
}
void h2_diag_server_mode(void (*net_line)(const char *line, size_t n));
#ifdef H2_LINUX_SERVER
/* server_main.c (Linux): what the Windows frame process does before it starts the game. No name dialog here:
 * the name comes from server.ini, else H2_SERVER_NAME, else "Halo 2 Server". */
void h2_server_linux_prep(void)
{
    char nm[20];
    h2_diag_server_mode(server_net_line);
    log_init();
    srv_name_get("name", nm, sizeof nm);
    if (!nm[0]) {
        const char *e = getenv("H2_SERVER_NAME");
        name_clean(e && *e ? e : "Halo 2 Server", nm, sizeof nm);
        WritePrivateProfileStringA("server", "name", nm, s_ini);
        fprintf(stderr, "[SERVER] no name in server.ini: using \"%s\" (change it on the web page or with set name)\n", nm);
    }
    h2_server_profiles_apply();
}
#endif

#ifndef H2_LINUX_SERVER

/* h2_frame.c: the frame process starts the tray icon instead of showing its window */
void h2_server_console_open(HWND frame)
{
    {   /* a console (dev) build's terminal: nothing of the server's goes there, so hide it. Not FreeConsole(): with it,
         * Windows' input thread failed fast 1 start in 8 on hpvictus (CoreMessaging 0xe0464645, an invalid handle;
         * 0 in 40 without it, 2026-12-07). The player build has no console. */
        HWND cw = GetConsoleWindow();
        if (cw) ShowWindow(cw, SW_HIDE);
    }
    h2_diag_server_mode(server_net_line);
    int cx = GetSystemMetrics(SM_CXSMICON), cy = GetSystemMetrics(SM_CYSMICON);
    s_ui_frame = frame;
    s_ui_taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
    s_ui_icon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, cx, cy, 0);
    s_ui_icon_big = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                      GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    if (!s_ui_icon) s_ui_icon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    if (!s_ui_icon_big) s_ui_icon_big = s_ui_icon;
    s_ui_bg = CreateSolidBrush(RGB(12, 12, 12));
    s_ui_bg_in = CreateSolidBrush(RGB(32, 32, 32));
    ui_tray(NIM_ADD, "starting");
    log_init();
    {
        /* the first start: ask for the server's name before the game starts; then the profiles carry the names */
        char nm[20];
        srv_name_get("name", nm, sizeof nm);
        if (!nm[0]) ui_name_show(1);
        h2_server_profiles_apply();
    }
}
/* ---- -cli: the server in a terminal instead of the tray (user, 2026-12-08) ----
 * "halo2_recomp.exe -cli" (or h2server.exe, which starts it so in its own terminal): no tray icon; this terminal
 * shows the server log (server.log in the server's logs folder, what the Console window shows) and takes the same commands. quit,
 * Ctrl+C or closing the terminal stops the server. The Linux server does the same with "h2server -cli". */
int h2_server_cli(void)
{
    static int v = -1;
    if (v < 0) {
        int argc = 0, i;
        LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        v = 0;
        for (i = 1; argv && i < argc; i++)
            if (!_wcsicmp(argv[i], L"-cli") || !_wcsicmp(argv[i], L"--cli") || !_wcsicmp(argv[i], L"/cli")) v = 1;
        if (argv) LocalFree(argv);
    }
    return v;
}
static BOOL WINAPI cli_ctrl(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        ui_append("\nStopping the server...\n");
        PostMessageA(s_ui_frame, WM_CLOSE, 0, 0);
        return TRUE;
    }
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        PostMessageA(s_ui_frame, WM_CLOSE, 0, 0);
        Sleep(3000);                    /* the frame closes the game (its job) meanwhile */
        return TRUE;
    }
    return FALSE;
}
static DWORD WINAPI cli_input_thread(void *arg)
{
    char line[256];
    (void)arg;
    while (fgets(line, sizeof line, stdin)) {
        char *copy;
        line[strcspn(line, "\r\n")] = 0;
        if ((copy = _strdup(line)) != NULL && !PostMessageA(s_ui_frame, UI_CLI_LINE, 0, (LPARAM)copy)) free(copy);
    }
    return 0;
}
/* the terminal: the one this program has (a console build), the one h2server.exe made for it, else a new one */
/* main.c, before the log takes stdout (h2_diag_start_log): keep the terminal's stdout for -cli */
void h2_server_cli_early(void)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h2_server_cli() || getenv("H2_FRAME_HWND")) return;      /* the game process has no terminal of its own */
    if (h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN)
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &s_cli_out_h, 0, FALSE, DUPLICATE_SAME_ACCESS);
}
static void cli_console(void)
{
    static int done;
    if (done) return;                   /* the first start's disc setup may have opened it already */
    done = 1;
    {   /* started by h2server.exe: its console, so Ctrl+C and closing the terminal reach cli_ctrl (the player
         * build has no console of its own; its stdin/stdout are h2server.exe's, handed over at its start) */
        const char *parent = getenv("H2_CLI_PARENT");
        if (!GetConsoleWindow() && parent && *parent == '1') AttachConsole(ATTACH_PARENT_PROCESS);
    }
    if (s_cli_out_h) {
        int fd = _open_osfhandle((intptr_t)s_cli_out_h, _O_WRONLY | _O_TEXT);
        if (fd >= 0) s_cli_out = _fdopen(fd, "w");
    }
    if (!s_cli_out) {                   /* the player build started without a terminal (a shortcut): a new one */
        if (!GetConsoleWindow()) AllocConsole();
        freopen("CONIN$", "r", stdin);
        s_cli_out = fopen("CONOUT$", "w");
    }
    if (s_cli_out) setvbuf(s_cli_out, NULL, _IONBF, 0);
    {   /* escape sequences (clear) */
        HANDLE o = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        DWORD mode = 0;
        if (o != INVALID_HANDLE_VALUE) {
            if (GetConsoleMode(o, &mode)) SetConsoleMode(o, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
            CloseHandle(o);
        }
    }
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleTitleA("Halo 2 server");
}
/* the first start's disc setup (h2_first_setup.c), before the server's terminal is open: its lines go there */
void h2_server_cli_print(const char *text)
{
    cli_console();
    if (s_cli_out) fputs(text, s_cli_out);
}
void h2_server_terminal_open(HWND frame)
{
    char nm[64];
    s_ui_cli = 1;
    s_ui_frame = frame;
    cli_console();
    h2_diag_server_mode(server_net_line);
    log_init();
    ui_append("Halo 2 Recomp dedicated server (in this terminal: -cli). Type help for the commands; quit or Ctrl+C stops it.\n\n");
    srv_name_get("name", nm, sizeof nm);
    while (!nm[0]) {                    /* the first start: the name, asked here instead of the name window */
        char typed[64];
        const char *err;
        ui_append("The server's name, as players see it in System Link (Enter for \"" UI_NAME_DEFAULT "\"): ");
        if (!fgets(typed, sizeof typed, stdin)) typed[0] = 0;
        typed[strcspn(typed, "\r\n")] = 0;
        trim(typed);
        err = srv_set_name(0, typed[0] ? typed : UI_NAME_DEFAULT, "first start");
        if (err) { char t[160]; snprintf(t, sizeof t, "  Not saved: %s.\n", err); ui_append(t); }
        srv_name_get("name", nm, sizeof nm);
    }
    h2_server_profiles_apply();
    {   /* the log from here on (an earlier run's lines stay in the file) */
        char p[MAX_PATH];
        FILE *f;
        snprintf(p, sizeof p, "%s\\%s\\logs\\server.log", s_dir, h2_data_name());
        if ((f = fopen(p, "rb")) != NULL) { fseek(f, 0, SEEK_END); s_ui_log_at = ftell(f); fclose(f); }
    }
    SetConsoleCtrlHandler(cli_ctrl, TRUE);
    CreateThread(NULL, 0, cli_input_thread, NULL, 0, NULL);
}

/* every 100 ms (the frame's watch timer): the console's new log lines, the tooltip every 3 s */
void h2_server_console_tick(void)
{
    static DWORD last_tip;
    DWORD now = GetTickCount();
    if (s_ui_cli || (s_con && IsWindowVisible(s_con))) ui_tail(0);
    if (now - last_tip > 3000) {
        char tip[200];
        last_tip = now;
        if (ui_call("tip", tip, sizeof tip)) {
            if (s_ui_cli) {             /* the terminal's title instead of the tray's tooltip */
                char t[240];
                size_t i;
                snprintf(t, sizeof t, "Halo 2 server - %s", tip);
                for (i = 0; t[i]; i++) if (t[i] == '\n' || t[i] == '\r') t[i] = ' ';
                SetConsoleTitleA(t);
            } else ui_tray(NIM_MODIFY, tip);
        }
    }
}
/* the frame's window messages first: 1 = handled (*res is the result) */
int h2_server_ui_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res)
{
    (void)h;
    if (!s_ui_frame) return 0;
    if (m == UI_RESTART_MSG) {          /* the web page's Restart Server (h2_server_web.inc) */
        ui_restart();
        *res = 0;
        return 1;
    }
    if (m == UI_CLI_LINE) {             /* a line typed in the terminal (cli_input_thread): run here, as the window's are */
        char *line = (char *)l;
        if (line) { ui_run_line(line); free(line); }
        *res = 0;
        return 1;
    }
    if (m == UI_TRAY_MSG) {
        switch (LOWORD(l)) {
        case WM_CONTEXTMENU: ui_menu((short)LOWORD(w), (short)HIWORD(w)); break;
        case WM_LBUTTONDBLCLK: case NIN_KEYSELECT: ui_console_show(); break;
        }
        *res = 0;
        return 1;
    }
    if (s_ui_taskbar_msg && m == s_ui_taskbar_msg) { ui_tray(NIM_ADD, NULL); *res = 0; return 1; }   /* Explorer restarted */
    if (m == WM_ACTIVATE || m == WM_SETFOCUS) { *res = 0; return 1; }   /* hidden: don't hand focus to the game */
    if (m == WM_DESTROY && s_ui_cli) {
        if (s_qr) DestroyWindow(s_qr);
        ui_append("The server has stopped.\n");
    }
    if (m == WM_DESTROY && !s_ui_cli) {
        NOTIFYICONDATAW nd;
        memset(&nd, 0, sizeof nd);
        nd.cbSize = sizeof nd; nd.hWnd = s_ui_frame; nd.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nd);
        if (s_con) DestroyWindow(s_con);
        if (s_qr) DestroyWindow(s_qr);
    }
    return 0;
}
#endif /* !H2_LINUX_SERVER: the tray */
