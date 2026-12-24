/*
 * settings_ui.h -- the settings both menus show (the F1 menu, src/overlay.c, and config.exe, native/config/config.c),
 * from one table: lang/settings_table.json, made into settings_table.h by scripts/make_settings_table.py. The same
 * file gives RecompLauncher its settings (scripts/recomplauncher_manifest.py).
 *
 * A setting's value is an index into its row's choices; the row says what settings.ini holds for each.
 */
#ifndef H2_SETTINGS_UI_H
#define H2_SETTINGS_UI_H

#include "settings_table.h"

typedef struct {
    int tab;                         /* SU_TAB_* */
    const char *label;               /* English; drawn through T() */
    const char *section, *key;       /* settings.ini */
    int n;                           /* choices */
    const char *const *txt;          /* each choice's text (NULL: the language names, h2_lang.h) */
    const int *val;                  /* what settings.ini holds for each (NULL: the language codes) */
    int def;                         /* the default's index */
    int next_start;                  /* the running game takes it at its next start */
    int wrap;                        /* stepping past the last choice goes round to the first */
    const char *help;                /* one or two sentences for the help box */
} SuRow;

extern const SuRow su_rows[SU_COUNT];
extern const char *const su_tab_name[SU_TAB_COUNT];

/* The rows of a tab, in order; returns how many. */
int su_tab_rows(int tab, int *ids, int max);
/* A choice's text (English, for T()) and the next index going dir (-1 / +1). */
const char *su_text(int id, int ix);
/* The help box's text for a row at this choice: the Language row says whether that language has a voice pack
 * (h2_voices.h; root: the install folder, NULL the working folder). */
const char *su_help(int id, int ix, const char *root);
int su_step(int id, int ix, int dir);
/* The index for a value settings.ini holds: the exact one, or the nearest below. */
int su_index_of(int id, int value);

/* settings.ini <-> indexes, every row. defaults: the defaults, not the file (the language stays as it was). */
void su_load_ini(const char *path, int ix[SU_COUNT], int defaults);
void su_save_ini(const char *path, const int ix[SU_COUNT]);

/* The F1 menu's settings (settings.h) <-> indexes. */
struct Halo2Settings;
int  su_get(const struct Halo2Settings *s, int id);
void su_set(struct Halo2Settings *s, int id, int ix);

/* Why a row can't be changed now, for the help box (English, for T()); NULL when it can. */
typedef struct {
    int widescreen_ix;               /* the Widescreen row's index */
    int live_rules;                  /* an Xbox Live or XLink Kai game: the game's own view and no mouse aim */
    int identity;                    /* a verified console identity (System Link with Xbox and xemu) */
    int hires_installed;             /* the hi-res texture pack is in <install>\textures */
} SuState;
const char *su_unavailable(int id, const SuState *st);

#endif
