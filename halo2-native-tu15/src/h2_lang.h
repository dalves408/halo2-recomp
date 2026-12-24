/*
 * h2_lang.h -- the language setting (settings.ini [display] language).
 *
 * Two things follow it:
 *   - the game's own text: Halo 2 reads the console's language setting when it starts (the toolkit answers it from
 *     RECOMP_XC_LANGUAGE), so a change applies at the next start. The USA/Europe disc holds all eight languages;
 *   - the F1 menu's and Config.exe's text (halo_ui.c's ui_text), at once. The table is h2_lang_table.h, made by
 *     scripts/make_lang_table.py from lang/ui_strings.json.
 */
#ifndef H2_LANG_H
#define H2_LANG_H

/* The setting's index, in the console's order (the Xbox language number is the index + 1). */
enum { H2_LANG_EN, H2_LANG_JA, H2_LANG_DE, H2_LANG_FR, H2_LANG_ES, H2_LANG_IT, H2_LANG_KO, H2_LANG_ZH, H2_LANG_COUNT };

/* settings.ini's codes ("en", "ja", ...) and each language's own name (UTF-8: "Deutsch", "日本語"...). */
extern const char *const h2_lang_code[H2_LANG_COUNT];
extern const char *const h2_lang_name[H2_LANG_COUNT];

/* The index for a settings.ini code; English for anything else. */
int h2_lang_from_code(const char *code);
/* The index saved in settings.ini at path (English when there is none). */
int h2_lang_load(const char *ini_path, int def);     /* def: when the file has none */
void h2_lang_save(const char *ini_path, int lang);

/* The menus' language from now on, and now. */
void h2_tr_set(int lang);
int  h2_tr_lang(void);
/* The text in the menus' language, as UTF-8; the English when the table has none. */
const char *h2_tr(const char *en);
#define T(s) h2_tr(s)

#endif
