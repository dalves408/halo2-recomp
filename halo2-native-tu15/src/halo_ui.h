/*
 * halo_ui.h -- GDI drawing in the look of the Halo 2 manuals (deep blue
 * gradient, chamfered panels, white headings, yellow single-wield and orange
 * dual-wield notes), shared by Config.exe and the in-game F1 menu.
 */
#ifndef H2_HALO_UI_H
#define H2_HALO_UI_H

#include <windows.h>
#include "keybinds.h"

typedef struct {
    float s;                         /* scale: 1.0 at a 960x640 layout */
    HFONT title, head, body, fine, key;
} UiFonts;

void ui_fonts_make(UiFonts *f, float scale);
void ui_fonts_free(UiFonts *f);
int  ui_px(const UiFonts *f, int v);

void ui_background(HDC dc, const RECT *r);
void ui_chamfer(HDC dc, const RECT *r, int c, COLORREF fill, COLORREF border);
/* s in the menus' language (h2_lang.h), drawn as UTF-16 in a font that has its script */
void ui_text(HDC dc, HFONT font, COLORREF color, const RECT *r, const char *s, UINT fmt);
/* how wide ui_text draws s */
int  ui_text_width(HDC dc, HFONT font, const char *s);

/* The title band: title at the left, tabs after it, the wield legend at the
 * right (legend != 0). tab_rects gets each tab's rectangle. */
void ui_header(HDC dc, const UiFonts *f, const RECT *band, const char *title,
               const char *const *tabs, int ntabs, int active, int tabs_focused,
               int legend, RECT *tab_rects);

/* A setting: label, then "<  value  >". */
void ui_option_row(HDC dc, const UiFonts *f, const RECT *row, const char *label, const char *value,
                   int selected, int hover, RECT *left, RECT *right);
/* The same with flags: UI_ROW_NEXT_START draws a small clock after the label (the running game takes it at its
 * next start); UI_ROW_OFF greys the row and leaves out its arrows (*left and *right come back empty). */
#define UI_ROW_NEXT_START 1
#define UI_ROW_OFF        2
void ui_setting_row(HDC dc, const UiFonts *f, const RECT *row, const char *label, const char *value,
                    int selected, int hover, int flags, RECT *left, RECT *right);
void ui_next_start_mark(HDC dc, const UiFonts *f, int cx, int cy, COLORREF c);
void ui_button(HDC dc, const UiFonts *f, const RECT *r, const char *text, int selected, int hover);

/* The settings pages' art: line icons, the tab strip (evenly split, an icon before each name), a panel with the
 * page's icon large on a dial, and the help box for the selected setting (its name, what it does, and why it
 * can't be changed now or that it takes effect at the next start). */
enum { UI_ICON_DISPLAY, UI_ICON_GRAPHICS, UI_ICON_GAMEPLAY, UI_ICON_NETWORK, UI_ICON_CONTROLS, UI_ICON_EXTRAS,
       UI_ICON_LIVE, UI_ICON_AUDIO };
void ui_icon(HDC dc, int icon, int cx, int cy, int size, int width, COLORREF c);
void ui_tabs(HDC dc, const UiFonts *f, const RECT *strip, const char *const *tabs, const int *icons, int n,
             int active, int focused, int hover, RECT *rects);
void ui_art_panel(HDC dc, const UiFonts *f, const RECT *r, int icon, const char *title);
void ui_help_box(HDC dc, const UiFonts *f, const RECT *r, const char *title, const char *text, const char *why_off,
                 int next_start);
/* A progress bar: a dark box filled to permille/1000 (none when < 0), text in the middle (text_c 0: white). */
void ui_progress(HDC dc, const UiFonts *f, const RECT *r, int permille, const char *text, COLORREF text_c);
/* A panel for a job (the texture download, the Map Pack disc): a title, a line or two, a button at the bottom right
 * (button NULL: none; its rectangle in *button_r) and, with status, a progress bar beside it (orange text if failed). */
int ui_job_panel(HDC dc, const UiFonts *f, const RECT *r, const char *title, const char *text, const char *button,
                 int button_sel, int button_hover, RECT *button_r, int permille, const char *status, int failed);
/* A tick box with its label; a one-line field (a file path: shortened in the middle; placeholder: dim text). */
void ui_checkbox(HDC dc, const UiFonts *f, const RECT *r, const char *label, int checked, int hover);
void ui_field(HDC dc, const UiFonts *f, const RECT *r, const char *text, int placeholder, int hover);
void ui_section(HDC dc, const UiFonts *f, const RECT *row, const char *text);
/* The "new version" strip: highlighted text and an UPDATE button (its
 * rectangle in *button). */
void ui_update_banner(HDC dc, const UiFonts *f, const RECT *r, const char *text, int selected, int hover,
                      RECT *button);

/* The controls page. Rows 0..kb_action_count-1 are actions (columns 0..2 are
 * key slots); the next UI_MOUSE_ROWS are the settings from SU_MOUSE_AIM on (settings_table.json's CONTROLS rows, in its
 * order): the first UI_MOUSE_SECTION of them under Mouse, the others (vibration, gyro aiming) under Controller. */
#define UI_MOUSE_SECTION 5
#define UI_MOUSE_ROWS 10
#define UI_HIT_PREV  (-1)            /* a setting's "<" */
#define UI_HIT_NEXT  (-2)            /* a setting's ">" */
#define UI_HIT_BUTTON (-3)           /* the button row (UiControls.button) */
typedef struct { int row, col; RECT r; } UiHit;
typedef struct {
    const KbMap *map;
    int sel_row, sel_col;            /* -1: nothing selected */
    int listening;                   /* the selected slot waits for a key */
    int hover_row, hover_col;
    const char *opt_label[UI_MOUSE_ROWS];
    const char *opt_val[UI_MOUSE_ROWS];
    int opt_flags[UI_MOUSE_ROWS];    /* UI_ROW_* */
    const char *button;              /* a button under the mouse rows (row kb_action_count + UI_MOUSE_ROWS); NULL: none */
} UiControls;
int ui_controls_rows(void);
int ui_controls(HDC dc, const UiFonts *f, const RECT *area, const UiControls *c, UiHit *hits, int max);

#endif
