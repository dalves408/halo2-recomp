/* h2_tidy.h: campaign voice files a player copied into the wrong place, put where they belong (2026-12-24, the user).
 *
 * Before voice packs, players got other voices by copying a Spanish or German disc's maps over the ones in game_files.
 * Those 16 files have a size of their own on every known disc (installer/voices_manifest.h), so a look at the sizes
 * tells whose they are:
 *   - a full Spanish or German set in game_files (or in a folder of its own there, or loose under Voices) becomes the
 *     voice pack Voices\<Language>\;
 *   - English files that lie elsewhere in the install go back to game_files\maps where one is missing.
 * Files are renamed, inside the install folder, and put back when one cannot be; only a second copy of a file the pack
 * already has is deleted. An incomplete set, or one mixed with English files, stays where it is (without it a level would
 * have no file at all), and so does anything of another size: a mod, or a disc not known.
 * Included by the game (h2_voices.c), Setup's halo2_import and halo2_voices. Paths are relative or in the system's
 * narrow encoding. */
#ifndef H2_TIDY_H
#define H2_TIDY_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <strings.h>
#include <unistd.h>
#endif
#ifndef VO_FILES
#include "../installer/voices_manifest.h"
#endif

#define TIDY_DISCS ((int)(sizeof VO_DISC / sizeof *VO_DISC))
typedef struct {
    int moved[8];       /* files moved, by language (h2_lang.h's index; 0: English put back) */
    int stray[8];       /* known files of a language left in English's place: not a full set */
    int unknown;        /* campaign files in English's place of no known disc */
    int missing;        /* campaign files English lacks (after the moves) */
    int failed;         /* a set that could not be moved (the game is running?): all put back */
} H2Tidy;

typedef struct { char *path[TIDY_DISCS][VO_FILES][2]; int right[TIDY_DISCS][VO_FILES]; } TidyFound;   /* [..][0]: in game_files/maps */

static const char *tidy_lang(int lang)
{
    static const char *const n[8] = { "English", "Japanese", "German", "French", "Spanish", "Italian", "Korean", "Chinese" };
    return n[lang & 7];
}
static int tidy_same(const char *a, const char *b)
{
#ifdef _WIN32
    return !_stricmp(a, b);
#else
    return !strcasecmp(a, b);
#endif
}
static void tidy_dest(const char *root, int disc, int k, char *out, size_t n)
{
    if (!VO_DISC[disc].lang) snprintf(out, n, "%sgame_files/maps/%s", root, VO_NAME[k]);
    else snprintf(out, n, "%sVoices/%s/%s", root, tidy_lang(VO_DISC[disc].lang), VO_NAME[k]);
}
static int tidy_rename(const char *a, const char *b)
{
#ifdef _WIN32
    return MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(a, b) == 0;
#endif
}
static int tidy_there(const char *p)
{
#ifdef _WIN32
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
#else
    return access(p, F_OK) == 0;
#endif
}
static void tidy_mkdir(const char *p)
{
#ifdef _WIN32
    _mkdir(p);
#else
    mkdir(p, 0755);
#endif
}

static void tidy_file(TidyFound *t, H2Tidy *r, const char *root, const char *dir, const char *name, unsigned long long size)
{
    char p[1024], want[1024], maps[1024];
    int d, k, in_maps, known = 0;
    for (k = 0; k < VO_FILES && !tidy_same(name, VO_NAME[k]); k++) {}
    if (k == VO_FILES) return;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    snprintf(maps, sizeof maps, "%sgame_files/maps", root);
    in_maps = tidy_same(dir, maps);
    for (d = 0; d < TIDY_DISCS; d++) {
        if (size != VO_DISC[d].f[k].size) continue;
        known = 1;
        tidy_dest(root, d, k, want, sizeof want);
        if (tidy_same(p, want)) t->right[d][k] = 1;
        else if (!t->path[d][k][!in_maps] && (t->path[d][k][!in_maps] = (char *)malloc(strlen(p) + 1)) != NULL)
            strcpy(t->path[d][k][!in_maps], p);
    }
    if (in_maps && !known) r->unknown++;
}

static void tidy_scan(TidyFound *t, H2Tidy *r, const char *root, const char *dir, int depth)
{
    size_t dl = strlen(dir), rl = strlen(root);
    if (dl > 5 && !strcmp(dir + dl - 5, ".part")) return;       /* a voice pack being copied */
#ifdef _WIN32
    char pat[1024];
    struct __finddata64_t f;
    intptr_t h;
    snprintf(pat, sizeof pat, "%s%s*", dir, dl ? "/" : "");
    if ((h = _findfirst64(pat, &f)) == -1) return;
    do {
        char sub[1024];
        if (f.name[0] == '.') continue;
        snprintf(sub, sizeof sub, "%s%s%s", dir, dl ? "/" : "", f.name);
        if (!(f.attrib & _A_SUBDIR)) { if (dl > rl) tidy_file(t, r, root, dir, f.name, (unsigned long long)f.size); }
        else if (depth > 0 && !(dl <= rl && (tidy_same(f.name, "data") || tidy_same(f.name, "textures")))
                 && !(GetFileAttributesA(sub) & FILE_ATTRIBUTE_REPARSE_POINT)) tidy_scan(t, r, root, sub, depth - 1);
    } while (_findnext64(h, &f) == 0);
    _findclose(h);
#else
    DIR *h = opendir(dl ? dir : ".");
    struct dirent *e;
    if (!h) return;
    while ((e = readdir(h)) != NULL) {
        char sub[1024];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(sub, sizeof sub, "%s%s%s", dir, dl && dir[dl - 1] != '/' ? "/" : "", e->d_name);
        /* the folders right in the install may be links (game_files on another drive); none below them is followed */
        if ((dl <= rl ? stat(sub, &st) : lstat(sub, &st)) != 0) continue;
        if (S_ISREG(st.st_mode)) { if (dl > rl) tidy_file(t, r, root, dir, e->d_name, (unsigned long long)st.st_size); }
        else if (S_ISDIR(st.st_mode) && depth > 0 &&
                 !(dl <= rl && (tidy_same(e->d_name, "data") || tidy_same(e->d_name, "textures")))) tidy_scan(t, r, root, sub, depth - 1);
    }
    closedir(h);
#endif
}

/* install: the install folder, "" or NULL for the working folder. act 0: only say what would be done; 1: do it; 2: also
 * take an incomplete set out of English's place (the English files are about to be copied there). */
static void h2_tidy(const char *install, int act, H2Tidy *r)
{
    static const int DEPTH = 5;
    TidyFound *t = (TidyFound *)calloc(1, sizeof *t);
    char root[700], dir[1024], a[1024];
    int d, k, i;
    memset(r, 0, sizeof *r);
    if (!t) return;
    snprintf(root, sizeof root, "%s", install ? install : "");
    k = (int)strlen(root);
    while (k > 1 && (root[k - 1] == '/' || root[k - 1] == '\\')) root[--k] = 0;
    if (k) strcat(root, "/");
    snprintf(a, sizeof a, "%sgame_files/maps", root);
    if (!tidy_there(a)) { free(t); return; }                    /* not set up yet, or a development folder */
    root[k] = 0;
    {   /* the scan names its folders as tidy_dest does: "<root>/x", or "x" in the working folder */
        char base[700];
        snprintf(base, sizeof base, "%s", root);
        if (k) strcat(root, "/");
        tidy_scan(t, r, root, base, DEPTH);
    }
    for (d = 0; d < TIDY_DISCS; d++) {                          /* the other languages' first: English's place gets free */
        int lang = VO_DISC[d].lang, have = 0, wrong = 0, n = 0, eng = 0, gap = 0, from[VO_FILES], ok = 1;
        if (!lang) continue;
        for (k = 0; k < VO_FILES; k++) {
            from[k] = t->right[d][k] ? -1 : t->path[d][k][0] ? 0 : t->path[d][k][1] ? 1 : -1;
            wrong += t->path[d][k][0] != NULL;
            n += from[k] >= 0 || t->path[d][k][0];
            have += t->right[d][k] || from[k] >= 0;
            for (i = 0; i < TIDY_DISCS; i++) {
                if (VO_DISC[i].lang) continue;
                eng += t->right[i][k];                          /* English files in their place */
                gap += t->path[d][k][0] && !t->path[i][k][1];   /* a place this language would leave empty */
            }
        }
        if (!n) continue;
        if ((have < VO_FILES || (eng && gap)) && !(act == 2 && wrong)) { r->stray[lang] = wrong; continue; }
        if (!act) { r->moved[lang] = n; continue; }
        snprintf(dir, sizeof dir, "%sVoices", root); tidy_mkdir(dir);
        snprintf(dir, sizeof dir, "%sVoices/%s", root, tidy_lang(lang)); tidy_mkdir(dir);
        for (k = 0; k < VO_FILES && ok; k++) {
            if (from[k] < 0) continue;
            tidy_dest(root, d, k, a, sizeof a);
            if (tidy_rename(t->path[d][k][from[k]], a)) r->moved[lang]++;
            else ok = 0;
        }
        if (!ok) {                                              /* all or nothing (k: one past the one that failed) */
            for (i = 0; i < k - 1; i++) {
                if (from[i] < 0) continue;
                tidy_dest(root, d, i, a, sizeof a);
                tidy_rename(a, t->path[d][i][from[i]]);
            }
            r->failed = 1; r->moved[lang] = 0; r->stray[lang] = wrong;
        } else for (k = 0; k < VO_FILES; k++)                   /* the pack has it already: the copy in English's place goes */
            if (t->right[d][k] && t->path[d][k][0] && remove(t->path[d][k][0]) == 0) r->moved[lang]++;
    }
    for (d = 0; d < TIDY_DISCS; d++) {                          /* English: each missing file that lies elsewhere */
        if (VO_DISC[d].lang) continue;
        for (k = 0; k < VO_FILES; k++) {
            int taken = 0;
            if (t->right[d][k]) continue;
            tidy_dest(root, d, k, a, sizeof a);
            if (act) taken = tidy_there(a);
            else for (i = 0; i < TIDY_DISCS; i++) taken |= t->path[i][k][0] && !r->moved[VO_DISC[i].lang];
            if (!taken && t->path[d][k][1] && (!act || tidy_rename(t->path[d][k][1], a))) r->moved[0]++;
            else if (!taken) r->missing++;
        }
    }
    for (d = 0; d < TIDY_DISCS; d++) for (k = 0; k < VO_FILES; k++) { free(t->path[d][k][0]); free(t->path[d][k][1]); }
    free(t);
}

#ifdef H2_TIDY_WIDE     /* the installers: a wide install path (their windows.h may be installer/posix's) */
static void h2_tidy_w(const WCHAR *install, int act, H2Tidy *r)
{
#ifdef H2_IMPORT_POSIX
    char p[1024], *q;
    size_t n = wcstombs(p, install, sizeof p - 1);
    memset(r, 0, sizeof *r);
    if (n == (size_t)-1) return;
    p[n] = 0;
    for (q = p; *q; q++) if (*q == '\\') *q = '/';
    h2_tidy(p, act, r);
#else
    WCHAR old[MAX_PATH];
    memset(r, 0, sizeof *r);
    if (!GetCurrentDirectoryW(MAX_PATH, old) || !SetCurrentDirectoryW(install)) return;     /* any path: worked on from inside */
    h2_tidy("", act, r);
    SetCurrentDirectoryW(old);
#endif
}
#endif
#endif
