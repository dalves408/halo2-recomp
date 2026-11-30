/*
 * h2_lang_en.c -- English-only stand-in for h2_lang.c (h2_lang.h), for programs that never change language.
 *
 * The updater draws with halo_ui.c, which asks h2_tr() for every string, but it never sets a language. Linking the
 * full translation table into it only made it bigger (and in 1.1.4 tripped a generic antivirus match), so it links
 * this instead: the same text, without the table.
 */
#include "h2_lang.h"

void h2_tr_set(int lang) { (void)lang; }
int  h2_tr_lang(void) { return H2_LANG_EN; }
const char *h2_tr(const char *en) { return en ? en : ""; }
