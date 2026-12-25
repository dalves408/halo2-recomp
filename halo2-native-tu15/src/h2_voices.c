/* h2_voices.c: see h2_voices.h. Shared by the game (Windows, Linux, Android) and config.exe. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include "h2_voices.h"
#ifndef H2_VOICES_NO_GAME
#include "h2_tidy.h"
#endif

static const char *const NAMES[8] = { "English", "Japanese", "German", "French", "Spanish", "Italian", "Korean", "Chinese" };
static const char *const FILES[] = {
    "00a_introduction.map", "01a_tutorial.map", "01b_spacestation.map", "03a_oldmombasa.map", "03b_newmombasa.map",
    "04a_gasgiant.map", "04b_floodlab.map", "05a_deltaapproach.map", "05b_deltatowers.map", "06a_sentinelwalls.map",
    "06b_floodzone.map", "07a_highcharity.map", "07b_forerunnership.map", "08a_deltacliffs.map",
    "08b_deltacontrol.map", "single_player_shared.map",
};
static int s_active;

const char *h2_voices_name(int lang) { return lang >= 0 && lang < 8 ? NAMES[lang] : ""; }

static int there(const char *p)
{
#ifdef _WIN32
    struct _stat64 st;
    return _stat64(p, &st) == 0 && st.st_size > 1000000;
#else
    struct stat st;
    return stat(p, &st) == 0 && st.st_size > 1000000;
#endif
}

int h2_voices_installed(const char *root, int lang, char *out, size_t n)
{
    char d[700], p[800];
    size_t i;
    if (lang < 0 || lang > 7) return 0;
    if (lang == 0) {                            /* the game's own files; "game": a development folder */
        snprintf(p, sizeof p, "%s%sgame_files/maps/shared.map", root && root[0] ? root : "", root && root[0] ? "/" : "");
        snprintf(d, sizeof d, "%s%s%s/maps", root && root[0] ? root : "", root && root[0] ? "/" : "", there(p) ? "game_files" : "game");
    }
    else if (root && root[0]) snprintf(d, sizeof d, "%s/%s/%s", root, H2_VOICES_DIR, NAMES[lang]);
    else snprintf(d, sizeof d, "%s/%s", H2_VOICES_DIR, NAMES[lang]);
    if (out) snprintf(out, n, "%s", d);
    for (i = 0; i < sizeof FILES / sizeof *FILES; i++) {
        snprintf(p, sizeof p, "%s/%s", d, FILES[i]);
        if (!there(p)) return 0;
    }
    return 1;
}

int h2_voices_default(const char *root)
{
    int i;
    if (h2_voices_installed(root, 0, NULL, 0)) return 0;
    for (i = 1; i < 8; i++) if (h2_voices_installed(root, i, NULL, 0)) return i;
    return 0;
}

int h2_voices_default_ini(const char *ini)
{
    char root[700], *s;
    int i;
    if (!ini || !ini[0]) return 0;
    snprintf(root, sizeof root, "%s", ini);
    for (i = 0; i < 2; i++) {
        for (s = root + strlen(root); s > root && s[-1] != '/' && s[-1] != '\\'; s--) {}
        if (s == root) return h2_voices_default(NULL);      /* a path from the install folder */
        s[-1] = 0;
    }
    return h2_voices_default(root);
}

#ifndef H2_VOICES_NO_GAME
void xbox_path_set_maps_overlay(const char *dir);       /* the toolkit's kernel_path.c */

#ifdef _WIN32
#define tidy_setenv(k, v) _putenv_s(k, v)
#else
#define tidy_setenv(k, v) setenv(k, v, 1)
#endif
/* the answer goes on in the environment: on Windows the game is a second process of this program */
void h2_voices_tidy(void)
{
    static int done;
    const char *root = NULL;
    H2Tidy r;
    int i;
    if (done++) return;
#ifndef _WIN32
    root = getenv("H2_DIR");
#endif
    h2_tidy(root, 1, &r);
    for (i = 0; i < 8; i++) {
        char v[4];
        if (r.stray[i]) fprintf(stderr, "[VOICES] game_files has %d %s campaign file(s) in the English ones' place: %s\n", r.stray[i],
                                NAMES[i], r.failed ? "they could not be moved" : "not a full set, left there");
        if (!r.moved[i]) continue;
        fprintf(stderr, "[VOICES] %d %s campaign file(s) moved to %s\n", r.moved[i], NAMES[i], i ? "Voices" : "game_files/maps");
        snprintf(v, sizeof v, "%d", i);
        if (i) tidy_setenv("H2_VOICES_MOVED", v);
    }
    if (r.unknown) fprintf(stderr, "[VOICES] game_files has %d campaign file(s) of no known disc (a mod?): left there\n", r.unknown);
}
int h2_voices_moved(int *english)
{
    const char *v = getenv("H2_VOICES_MOVED"), *root = NULL;
    if (!v || !v[0]) return -1;
#ifndef _WIN32
    root = getenv("H2_DIR");
#endif
    *english = h2_voices_installed(root, 0, NULL, 0);
    return atoi(v) & 7;
}

int h2_voices_boot(int lang)
{
    char d[700];
    const char *root = NULL;
    int use = lang;
    h2_voices_tidy();
#ifndef _WIN32
    root = getenv("H2_DIR");                    /* the install folder (app_linux.c, app_android.c) */
#endif
    if (!h2_voices_installed(root, use, NULL, 0)) use = h2_voices_default(root);
    s_active = use > 0 && h2_voices_installed(root, use, d, sizeof d);
    xbox_path_set_maps_overlay(s_active ? d : NULL);
    if (s_active) fprintf(stderr, "[VOICES] %s voice pack in use (%s)%s\n", NAMES[use], d,
                          use == lang ? "" : ": the Language setting's own are not here");
    else if (lang > 0) fprintf(stderr, "[VOICES] no %s voice pack: the disc's own voices\n", h2_voices_name(lang));
    return s_active;
}
#endif
int h2_voices_active(void) { return s_active; }
