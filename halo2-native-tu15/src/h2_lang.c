/*
 * h2_lang.c -- the language setting and the menus' text in it (h2_lang.h). Shared by the game, the downloader and
 * Config.exe.
 */
#include <windows.h>
#include <stddef.h>
#include <string.h>

#include "h2_lang.h"

const char *const h2_lang_code[H2_LANG_COUNT] = { "en", "ja", "de", "fr", "es", "it", "ko", "zh" };
const char *const h2_lang_name[H2_LANG_COUNT] = {
    "English",
    "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",                    /* 日本語 */
    "Deutsch",
    "Fran\xC3\xA7" "ais",
    "Espa\xC3\xB1" "ol",
    "Italiano",
    "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4",                    /* 한국어 */
    "\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87",        /* 繁體中文 */
};

typedef struct {
    const char *en;
    const char *tr[H2_LANG_COUNT - 1];  /* Japanese, German, French, Spanish, Italian, Korean, Chinese */
} Row;

static const Row k_rows[] = {
#include "h2_lang_table.h"
};

static volatile int s_lang;

int h2_lang_from_code(const char *code)
{
    int i;
    for (i = 0; code && i < H2_LANG_COUNT; i++)
        if (!_stricmp(code, h2_lang_code[i])) return i;
    return H2_LANG_EN;
}

int h2_lang_load(const char *ini_path, int def)
{
    char v[16] = "";
    if (def < 0 || def >= H2_LANG_COUNT) def = H2_LANG_EN;
    if (!ini_path || !ini_path[0]) return def;
    GetPrivateProfileStringA("display", "language", h2_lang_code[def], v, sizeof v, ini_path);
    return h2_lang_from_code(v);
}

void h2_lang_save(const char *ini_path, int lang)
{
    if (!ini_path || !ini_path[0]) return;
    if (lang < 0 || lang >= H2_LANG_COUNT) lang = H2_LANG_EN;
    WritePrivateProfileStringA("display", "language", h2_lang_code[lang], ini_path);
}

void h2_tr_set(int lang) { s_lang = (lang >= 0 && lang < H2_LANG_COUNT) ? lang : H2_LANG_EN; }
int  h2_tr_lang(void) { return s_lang; }

const char *h2_tr(const char *en)
{
    size_t i;
    int l = s_lang;
    if (!en || l <= H2_LANG_EN || !en[0]) return en;
    for (i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++)
        if (!strcmp(k_rows[i].en, en))
            return k_rows[i].tr[l - 1] ? k_rows[i].tr[l - 1] : en;
    return en;
}
