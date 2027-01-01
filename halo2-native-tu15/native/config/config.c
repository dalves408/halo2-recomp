/* Halo 2 Native 1.5 settings editor. Reads and writes the same files as the
 * in-game F1 menu: SaveData\settings.ini and SaveData\keymap.ini, in the
 * install folder. Drawn in the look of the Halo 2 manuals (src/halo_ui.c). */
#include <windows.h>
#include <windowsx.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "h2_layout.h"
#include "keybinds.h"
#include "../../src/h2_lang.h"
#include "halo_ui.h"
#include "settings_ui.h"
#include "update_check.h"
#include "version.h"
#include "extras.h"
#include "voices.h"
#include "identity.h"      /* the XBOX LIVE tab (it was Insignia Setup.exe) */
#include "texture_job.h"   /* installer/texture_job.c: the hi-res texture pack's download */

/* The settings, as indexes into each row's choices (src/settings_ui.h: the table the F1 menu shares). */
static int s_v[SU_COUNT];
static KbMap s_map;
static int s_v_file[SU_COUNT];        /* as read: SAVE writes only what was changed here since (save_all) */
static KbMap s_map_file;

/* The window. The first six pages are the table's tabs (SU_TAB_*). */
enum { PAGE_DISPLAY, PAGE_GRAPHICS, PAGE_GAMEPLAY, PAGE_NETWORK, PAGE_AUDIO, PAGE_PAD, PAGE_LIVE, PAGE_CONTROLS, PAGE_EXTRAS,
       PAGE_COUNT };
enum { B_RESET, B_SAVE, B_CANCEL, B_COUNT };
static const char *const B_TXT[B_COUNT] = { "RESET DEFAULTS", "SAVE", "CANCEL" };
static const char *const TABS[PAGE_COUNT] = { "DISPLAY", "GRAPHICS", "GAMEPLAY", "NETWORK", "AUDIO", "CONTROLLER", "XBOX LIVE",
                                              "CONTROLS", "EXTRAS" };
static const int TAB_ICON[PAGE_COUNT] = { UI_ICON_DISPLAY, UI_ICON_GRAPHICS, UI_ICON_GAMEPLAY, UI_ICON_NETWORK,
                                          UI_ICON_AUDIO, UI_ICON_CONTROLS, UI_ICON_LIVE, UI_ICON_KEYS, UI_ICON_EXTRAS };
/* The XBOX LIVE tab's buttons (identity.c does the work), and its hard-drive key box (a real edit control). */
enum { IDB_EEPROM, IDB_BIOS, IDB_KEYFILE, IDB_SHOW, IDB_DRIVE, IDB_RECOVER, IDB_SAVE, IDB_COUNT };
#define ID_KEY_EDIT 501
static RECT s_idb_r[IDB_COUNT];
static int s_hover_idb = -1;
static HFONT s_key_font;
static HBRUSH s_key_brush;
static const char *const PAGE_TITLE[6] = { "Display", "Graphics", "Gameplay", "Network", "Audio", "Controller" };
static const char *const PAGE_ABOUT[6] = {
    "How the game fills your screen.", "Picture quality and smoothness.",
    "The view, the HUD and the language.", "Playing with others over System Link.",
    "Volume, speakers and the room's echo.", "Which button does what while you play.",
};
#define BASE_W 1260   /* nine tabs (CONTROLLER, 2026-12-28; 1140 for eight, 1040 for seven) */
#define BASE_H 880
static float s_scale = 1.0f;
static int s_page = PAGE_DISPLAY;
static int s_ids[SU_COUNT], s_nids;   /* a settings tab's rows */
static int s_help_row = -1;           /* the row the help box explains: the last one pointed at */
static int s_sel_row = -1, s_sel_col = -1, s_listen;
static int s_hover_row = -1, s_hover_col = -1, s_hover_btn = -1, s_hover_tab = -1;
static char s_status[320];
static char s_fw_note[160];      /* the Network tab's firewall panel (fw_allow) */
static int s_fw_failed;
static UiHit s_hits[160];
static int s_nhits;
static RECT s_tab_r[PAGE_COUNT], s_btn_r[B_COUNT], s_upd_r, s_report_r, s_dl_r;
static int s_hover_upd, s_hover_report, s_hover_dl, s_upd_state = -1;

static int opt_page(void) { return s_page <= PAGE_PAD; }
static int s_clear_armed;             /* CONTROLS: Clear All asks once more */
static void key_box_place(void);
static void set_page(int page)
{
    s_page = page;
    key_box_place();
    s_nids = opt_page() ? su_tab_rows(s_page, s_ids, SU_COUNT) : 0;
    {   /* Bot difficulty is the game's F1 menu's (it shares the level with the servers on this PC) */
        int i, k = 0;
        for (i = 0; i < s_nids; i++) if (s_ids[i] != SU_BOT_DIFFICULTY) s_ids[k++] = s_ids[i];
        s_nids = k;
    }
    s_sel_row = s_sel_col = -1;
    s_help_row = -1;
    s_status[0] = 0;
    s_clear_armed = 0;
}


/* The install folder: the one holding build-ninja\ (this program lives there). */
static void install_root(char *root, size_t n)
{
    char *sl;
    root[0] = 0;
    if (!GetModuleFileNameA(NULL, root, (DWORD)n))
        return;
    if ((sl = strrchr(root, '\\')) != NULL) *sl = 0;
    if ((sl = strrchr(root, '\\')) != NULL && _stricmp(sl + 1, "build-ninja") == 0) *sl = 0;
}

/* <install>\SaveData\settings.ini (portable: nothing in the user profile). An
 * older %LOCALAPPDATA%\Halo2Native\settings.ini is copied there the first time. */
static void ini_path(char *buf, size_t n)
{
    char root[MAX_PATH], dir[MAX_PATH], old[MAX_PATH];
    buf[0] = 0;
    install_root(root, sizeof root);
    if (!root[0])
        return;
    h2_data_path(root, "", dir, sizeof dir);
    snprintf(buf, n, "%s\\settings.ini", dir);
    if (GetFileAttributesA(buf) == INVALID_FILE_ATTRIBUTES &&
        SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, old))) {
        strncat(old, "\\Halo2Native\\settings.ini", sizeof old - strlen(old) - 1);
        if (GetFileAttributesA(old) != INVALID_FILE_ATTRIBUTES) {
            CreateDirectoryA(dir, NULL);
            CopyFileA(old, buf, TRUE);
        }
    }
}

static void load_all(int defaults)
{
    char path[MAX_PATH], root[MAX_PATH];
    ini_path(path, sizeof path);
    /* RESET DEFAULTS keeps the language (it is the player's, not a tuning choice) */
    su_load_ini(path[0] ? path : NULL, s_v, defaults || !path[0]);
    if (!path[0] && !defaults) s_v[SU_LANGUAGE] = 0;
    h2_tr_set(s_v[SU_LANGUAGE]);
    install_root(root, sizeof root);
    if (defaults) kb_load_defaults(root, &s_map); else kb_load(root, &s_map);
    if (!defaults) {
        memcpy(s_v_file, s_v, sizeof s_v_file);
        s_map_file = s_map;
    }
}

static int save_all(HWND owner)
{
    char path[MAX_PATH], dir[MAX_PATH], root[MAX_PATH], *slash;
    int now[SU_COUNT], i;
    ini_path(path, sizeof path);
    if (!path[0]) {
        MessageBoxA(owner, "Could not find the install folder.", "Halo 2 Native", MB_ICONERROR);
        return 0;
    }
    snprintf(dir, sizeof dir, "%s", path);
    if ((slash = strrchr(dir, '\\')) != NULL) { *slash = 0; CreateDirectoryA(dir, NULL); }
    /* the game's F1 menu may have saved while this window was open: its changes stay, but for the rows changed here */
    su_load_ini(path, now, 0);
    for (i = 0; i < SU_COUNT; i++)
        if (s_v[i] != s_v_file[i]) now[i] = s_v[i];
    su_save_ini(path, now);
    install_root(root, sizeof root);
    if (memcmp(&s_map, &s_map_file, sizeof s_map) && !kb_save(root, &s_map)) {
        MessageBoxA(owner, "The controls could not be saved to keymap.ini in the data folder.",
                    "Halo 2 Native", MB_ICONERROR);
        return 0;
    }
    return 1;
}

/* ---- drawing -------------------------------------------------------------- */

static int px(int v) { return (int)(v * s_scale + 0.5f); }

static void video_row_rect(int i, RECT *r)
{
    int step = s_nids > 8 ? 436 / s_nids : 50;          /* above the help box: the AUDIO tab has eleven */
    int top = px(160) + i * px(step);
    SetRect(r, px(48), top, px(584), top + px(step - 8 < 34 ? step - 4 : step - 8));
}

/* System Link with Xbox consoles and xemu needs a verified console identity (2026-11-26): the XBOX LIVE tab
 * saves the identity's files, title keys included, only once the EEPROM and hard-drive key are
 * verified against the console's BIOS, and only that player has the console key. Without it the row is greyed. */
static int syslink_shown(void)
{
    static int v = -1;
    if (v < 0) {
        char root[MAX_PATH], f[MAX_PATH];
        install_root(root, sizeof root);
        h2_data_path(root, "Identity\\eeprom.bin", f, sizeof f);
        v = GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES;
        h2_data_path(root, "Identity\\titlekeys.bin", f, sizeof f);
        v = v && GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES;
    }
    return v;
}

static int hires_installed(void);
/* Why a setting can't be changed (NULL: it can). The Xbox Live rules are the running game's: none here. */
static const char *row_off(int id)
{
    SuState st;
    st.widescreen_ix = s_v[SU_WIDESCREEN];
    st.live_rules = 0;
    st.identity = syslink_shown();
    st.hires_installed = hires_installed();
    return su_unavailable(id, &st);
}

/* The hi-res texture pack (the texture addon) is in <install>\textures, where the game loads it. */
static int hires_outdated_cfg(void)
{
    char root[MAX_PATH];
    install_root(root, sizeof root);
    return tj_pack_outdated(root);
}

static int hires_installed(void)
{
    char root[MAX_PATH], dir[MAX_PATH + 16];
    DWORD a;
    install_root(root, sizeof root);
    snprintf(dir, sizeof dir, "%s\\textures", root);
    a = GetFileAttributesA(dir);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !tj_pack_outdated(root);
}

/* ---- XBOX LIVE (identity.c) ------------------------------------------------------------------------------------ */
/* The four steps' panels: 2 x 2 under the intro. */
static void live_panel(int i, int w, RECT *r)
{
    int col = i & 1, row = i >> 1, cw = (w - px(64) - px(16)) / 2;
    int x = px(32) + col * (cw + px(16)), y = px(206) + row * px(220);
    SetRect(r, x, y, x + cw, y + px(206));
}

/* Where the hard-drive key's edit box sits: inside step 3's field. */
static void key_box_rect(int w, RECT *field, RECT *edit)
{
    RECT p;
    live_panel(2, w, &p);
    SetRect(field, p.left + px(16), p.top + px(44), p.left + px(16) + px(300), p.top + px(80));
    SetRect(edit, field->left + px(10), field->top + px(9), field->right - px(10), field->bottom - px(8));
}

static void key_box_place(void)
{
    HWND e = id_key_edit(), main;
    RECT cr, field, edit;
    if (!e) return;
    main = GetParent(e);
    GetClientRect(main, &cr);
    key_box_rect(cr.right, &field, &edit);
    if (s_key_font) DeleteObject(s_key_font);
    s_key_font = CreateFontA(-px(13), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, 0,
                             CLEARTYPE_QUALITY, FIXED_PITCH, "Consolas");
    SendMessageA(e, WM_SETFONT, (WPARAM)s_key_font, FALSE);
    SetWindowPos(e, NULL, edit.left, edit.top, edit.right - edit.left, edit.bottom - edit.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | (s_page == PAGE_LIVE && !extras_playing() ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

/* A status line in the colour of what it says: done, still needed, or wrong. */
static COLORREF status_color(const char *t)
{
    if (!strncmp(t, "OK", 2) || !strncmp(t, "Saved", 5) || !strncmp(t, "Verified", 8) || !strncmp(t, "Account Recovery", 16))
        return RGB(120, 222, 150);
    if (!strncmp(t, "Needed", 6) || !strncmp(t, "Optional", 8) || !strncmp(t, "Not checked", 11) || !strncmp(t, "Locked", 6)
        || !strncmp(t, "Checking", 8) || !t[0])
        return RGB(150, 178, 210);
    return RGB(247, 148, 29);
}

static void live_title(HDC dc, const UiFonts *f, const RECT *p, const char *t)
{
    RECT r;
    ui_chamfer(dc, p, px(12), RGB(5, 20, 46), RGB(38, 92, 156));
    SetRect(&r, p->left + px(16), p->top + px(8), p->right - px(16), p->top + px(36));
    ui_text(dc, f->head, RGB(130, 206, 255), &r, t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void live_status(HDC dc, const UiFonts *f, int x0, int y0, int x1, int y1, const char *t)
{
    RECT r;
    SetRect(&r, x0, y0, x1, y1);
    ui_text(dc, f->fine, status_color(t), &r, t, DT_LEFT | DT_TOP | DT_WORDBREAK);
}

static void draw_live(HDC dc, const UiFonts *f, int w, int h)
{
    RECT r, p, field, edit;
    int v = id_verified();
    (void)h;
    SetRect(&r, px(36), px(150), w - px(36), px(198));
    ui_text(dc, f->fine, RGB(190, 214, 240), &r,
            "Play Halo 2 on Xbox Live through Insignia with your own Xbox console's identity and account. Your console "
            "must already be registered with Insignia. Nothing is sent anywhere until your EEPROM and hard-drive key are "
            "verified against your console's own BIOS.", DT_LEFT | DT_WORDBREAK);
    /* 1. EEPROM */
    live_panel(0, w, &p);
    live_title(dc, f, &p, "1. Your console's EEPROM");
    SetRect(&s_idb_r[IDB_EEPROM], p.right - px(16) - px(120), p.top + px(44), p.right - px(16), p.top + px(80));
    SetRect(&field, p.left + px(16), p.top + px(44), s_idb_r[IDB_EEPROM].left - px(10), p.top + px(80));
    ui_field(dc, f, &field, id_text(ID_T_EEPROM)[0] ? id_text(ID_T_EEPROM) : "eeprom.bin backed up from your console",
             !id_text(ID_T_EEPROM)[0], 0);
    ui_button(dc, f, &s_idb_r[IDB_EEPROM], "BROWSE...", 0, s_hover_idb == IDB_EEPROM);
    live_status(dc, f, p.left + px(16), p.top + px(92), p.right - px(16), p.bottom - px(10), id_text(ID_T_EEPROM_STATUS));
    /* 2. BIOS + MCPX ROM */
    live_panel(1, w, &p);
    live_title(dc, f, &p, "2. Your console's BIOS and MCPX boot ROM");
    SetRect(&r, p.left + px(16), p.top + px(40), p.right - px(16), p.top + px(76));
    ui_text(dc, f->fine, RGB(190, 214, 240), &r, "Proof the EEPROM is a real console's. Read only to check it and make "
            "Halo 2's keys; the BIOS and ROM are not copied or kept.", DT_LEFT | DT_WORDBREAK);
    SetRect(&s_idb_r[IDB_BIOS], p.left + px(16), p.top + px(80), p.left + px(16) + px(280), p.top + px(116));
    ui_button(dc, f, &s_idb_r[IDB_BIOS], "CHOOSE BIOS + MCPX ROM...", 0, s_hover_idb == IDB_BIOS);
    live_status(dc, f, p.left + px(16), p.top + px(126), p.right - px(16), p.bottom - px(10), id_text(ID_T_BIOS_STATUS));
    /* 3. hard-drive key: the edit box sits in the field */
    live_panel(2, w, &p);
    live_title(dc, f, &p, "3. Your console's hard-drive key");
    key_box_rect(w, &field, &edit);
    ui_field(dc, f, &field, "", 0, 0);
    SetRect(&s_idb_r[IDB_SHOW], field.right + px(12), field.top + px(4), field.right + px(100), field.bottom - px(4));
    ui_checkbox(dc, f, &s_idb_r[IDB_SHOW], "Show", id_key_shown(), s_hover_idb == IDB_SHOW);
    SetRect(&s_idb_r[IDB_KEYFILE], p.left + px(16), p.top + px(90), p.left + px(16) + px(230), p.top + px(126));
    ui_button(dc, f, &s_idb_r[IDB_KEYFILE], "FROM HDDINFO.TXT...", 0, s_hover_idb == IDB_KEYFILE);
    SetRect(&r, s_idb_r[IDB_KEYFILE].right + px(14), p.top + px(90), p.right - px(16), p.top + px(126));
    ui_text(dc, f->fine, RGB(150, 178, 210), &r, "32 hex digits. Your BIOS fills it in when the EEPROM holds it.",
            DT_LEFT | DT_VCENTER | DT_WORDBREAK);
    live_status(dc, f, p.left + px(16), p.top + px(136), p.right - px(16), p.bottom - px(10), id_text(ID_T_KEY_STATUS));
    /* 4. account */
    live_panel(3, w, &p);
    live_title(dc, f, &p, "4. Your Xbox Live account");
    SetRect(&r, p.left + px(16), p.top + px(38), p.right - px(16), p.top + px(84));
    ui_text(dc, f->fine, RGB(190, 214, 240), &r, "Recover it from Insignia (your gamertag and the 16-digit number on your "
            "insignia.live Web Dashboard), or load it from your console's drive: a dump, a raw image or an xemu .qcow2.",
            DT_LEFT | DT_WORDBREAK);
    SetRect(&s_idb_r[IDB_DRIVE], p.right - px(16) - px(120), p.top + px(88), p.right - px(16), p.top + px(122));
    SetRect(&field, p.left + px(16), p.top + px(88), s_idb_r[IDB_DRIVE].left - px(10), p.top + px(122));
    ui_field(dc, f, &field, id_text(ID_T_DRIVE)[0] ? id_text(ID_T_DRIVE) : "A drive dump or image (optional)",
             !id_text(ID_T_DRIVE)[0], 0);
    ui_button(dc, f, &s_idb_r[IDB_DRIVE], "BROWSE...", 0, s_hover_idb == IDB_DRIVE);
    SetRect(&s_idb_r[IDB_RECOVER], p.right - px(16) - px(260), p.bottom - px(48), p.right - px(16), p.bottom - px(12));
    ui_button(dc, f, &s_idb_r[IDB_RECOVER], v ? "RECOVER FROM INSIGNIA..." : "RECOVER (LOCKED)", 0,
              v && s_hover_idb == IDB_RECOVER);
    live_status(dc, f, p.left + px(16), p.top + px(130), s_idb_r[IDB_RECOVER].left - px(12), p.bottom - px(8),
                id_text(ID_T_DRIVE_STATUS));
    /* save */
    live_panel(2, w, &p);
    SetRect(&s_idb_r[IDB_SAVE], w - px(32) - px(240), p.bottom + px(16), w - px(32), p.bottom + px(56));
    ui_button(dc, f, &s_idb_r[IDB_SAVE], v ? "SAVE IDENTITY" : "SAVE (LOCKED)", v, v && s_hover_idb == IDB_SAVE);
    SetRect(&r, px(36), p.bottom + px(16), s_idb_r[IDB_SAVE].left - px(16), p.bottom + px(56));
    ui_text(dc, f->body, status_color(id_text(ID_T_STATUS)), &r, id_text(ID_T_STATUS),
            DT_LEFT | DT_VCENTER | DT_WORDBREAK);
}

static int live_click(int x, int y)
{
    POINT pt;
    RECT field, edit, cr;
    int i;
    pt.x = x; pt.y = y;
    GetClientRect(GetParent(id_key_edit()), &cr);
    key_box_rect(cr.right, &field, &edit);
    if (PtInRect(&field, pt)) { SetFocus(id_key_edit()); return 1; }
    for (i = 0; i < IDB_COUNT; i++) {
        if (!PtInRect(&s_idb_r[i], pt)) continue;
        switch (i) {
        case IDB_EEPROM: id_browse_eeprom(); break;
        case IDB_BIOS: id_choose_bios(); break;
        case IDB_KEYFILE: id_key_from_file(); break;
        case IDB_SHOW: id_toggle_show_key(); break;
        case IDB_DRIVE: id_browse_drive(); break;
        case IDB_RECOVER: id_recover(); break;
        case IDB_SAVE: id_save(); break;
        }
        return 1;
    }
    return 0;
}

/* The settings tabs' footer: how changes reach a running game, and this version. */
static const char *version_note(void)
{
    static char t[256];
    snprintf(t, sizeof t, T("A running game takes changes saved here at once, the marked ones at its next start. Version %s."), H2N_VERSION);
    return t;
}

static const char *voices_root(void)
{
    static char root[MAX_PATH];
    if (!root[0]) install_root(root, sizeof root);
    return root;
}

static void draw(HDC dc, int w, int h)
{
    UiFonts f;
    RECT r, band;
    int i;
    ui_fonts_make(&f, s_scale);
    SetRect(&r, 0, 0, w, h);
    ui_background(dc, &r);
    SetRect(&band, px(16), px(16), w - px(16), px(84));
    ui_header(dc, &f, &band, "SETTINGS", NULL, 0, 0, 0, s_page == PAGE_CONTROLS, NULL);
    {
        RECT strip;
        SetRect(&strip, px(32), px(96), w - px(32), px(138));
        ui_tabs(dc, &f, &strip, TABS, TAB_ICON, PAGE_COUNT, s_page, 0, s_hover_tab, s_tab_r);
    }
    /* Report a problem: in the title band, on both pages (left of the wield legend) */
    SetRect(&s_report_r, band.right - px(150) - px(200), band.top + px(14), band.right - px(150), band.bottom - px(14));
    ui_button(dc, &f, &s_report_r, "REPORT A PROBLEM", 0, s_hover_report);
    s_nhits = 0;
    if (s_page == PAGE_CONTROLS) {
        UiControls c;
        RECT area;
        memset(&c, 0, sizeof c);
        c.map = &s_map;
        c.sel_row = s_sel_row; c.sel_col = s_sel_col; c.listening = s_listen;
        c.hover_row = s_hover_row; c.hover_col = s_hover_col;
        for (i = 0; i < UI_MOUSE_ROWS; i++) {
            c.opt_label[i] = su_rows[SU_MOUSE_AIM + i].label;
            c.opt_val[i] = su_text(SU_MOUSE_AIM + i, s_v[SU_MOUSE_AIM + i]);
        }
        c.button2 = s_clear_armed ? "Press again to clear" : "Clear All";
        SetRect(&area, px(32), px(156), w - px(32), h - px(76));
        s_nhits = ui_controls(dc, &f, &area, &c, s_hits, (int)(sizeof s_hits / sizeof s_hits[0]));
    } else if (s_page == PAGE_EXTRAS) {
        RECT area;
        SetRect(&area, px(32), px(156), w - px(32), h - px(76));
        extras_draw(dc, &f, &area);
    } else if (s_page == PAGE_LIVE) {
        draw_live(dc, &f, w, h);
    } else {
        RECT help, art;
        int show = s_hover_row >= 0 ? s_hover_row : s_help_row;
        for (i = 0; i < s_nids; i++) {
            RECT row, l, rr;
            int id = s_ids[i], flags = 0;
            const char *off = row_off(id);
            video_row_rect(i, &row);
            if (off) flags |= UI_ROW_OFF;
            if (su_rows[id].next_start) flags |= UI_ROW_NEXT_START;
            ui_setting_row(dc, &f, &row, su_rows[id].label,
                           id == SU_HIRES && !hires_installed() ? (hires_outdated_cfg() ? "Update available" : "Not installed") : su_text(id, s_v[id]),
                           0, s_hover_row == i, flags, &l, &rr);
            if (off) continue;                 /* greyed: no arrows */
            s_hits[s_nhits].row = i; s_hits[s_nhits].col = UI_HIT_PREV; s_hits[s_nhits++].r = l;
            s_hits[s_nhits].row = i; s_hits[s_nhits].col = UI_HIT_NEXT; s_hits[s_nhits++].r = rr;
        }
        SetRect(&help, px(48), h - px(84) - px(190), px(584), h - px(84));   /* level with the art panel's foot */
        SetRectEmpty(&s_dl_r);
        if (s_page == PAGE_NETWORK) {
            RECT jp;                       /* System Link over a VPN: the firewall's public-network block lifted */
            SetRect(&jp, px(48), px(160) + s_nids * px(50) + px(14), px(584), help.top - px(14));
            ui_job_panel(dc, &f, &jp, "System Link over a VPN",
                         "ZeroTier, Hamachi, Radmin VPN and other VPN networks often count as public networks, where "
                         "Windows Firewall blocks the game. This allows the game on every network (asks for admin).",
                         "ALLOW IN FIREWALL", 1, s_hover_dl, &s_dl_r, -1, s_fw_note[0] ? s_fw_note : NULL, s_fw_failed);
        }
        if (s_page == PAGE_GRAPHICS && !hires_installed()) {
            RECT jp;                       /* no pack: download and install it from here */
            char line[200];
            int st = tj_state();
            tj_text(line, sizeof line);
            SetRect(&jp, px(48), px(160) + 5 * px(50) + px(14), px(584), help.top - px(14));
            ui_job_panel(dc, &f, &jp, "Hi-res texture pack",
                         "Not installed. Sharper textures for the whole game: a 3.8 GB download, 6.8 GB in the game "
                         "folder. If it stops, the next run resumes the download. The game's F1 menu can do the same.",
                         st == TJ_RUNNING ? "STOP" : "DOWNLOAD AND INSTALL", st != TJ_RUNNING, s_hover_dl, &s_dl_r,
                         tj_permille(), st == TJ_IDLE ? NULL : line, st == TJ_FAILED);
        }
        if (s_page == PAGE_GAMEPLAY) {
            RECT jp;                       /* the campaign's voices from another region's disc, by the Language row */
            char line[240];
            vj_text(line, sizeof line);
            SetRect(&jp, px(48), px(160) + s_nids * px(50) + px(14), px(584), help.top - px(14));
            ui_job_panel(dc, &f, &jp, "Voice packs",
                         "The campaign's voices in another language, from your own Halo 2 disc of that region (about "
                         "3.5 GB each). The Language setting above then uses them.",
                         vj_running() ? "STOP" : "ADD FROM DISC...", !vj_running(), s_hover_dl, &s_dl_r,
                         vj_permille(), line[0] ? line : NULL, vj_failed());
        }
        if (show >= 0 && show < s_nids) {
            int id = s_ids[show];
            ui_help_box(dc, &f, &help, su_rows[id].label, su_help(id, s_v[id], voices_root()),
                        row_off(id) ? row_off(id) : su_pad_note(id, &s_v[SU_PAD_JUMP]), su_rows[id].next_start);
        } else
            ui_help_box(dc, &f, &help, PAGE_TITLE[s_page], PAGE_ABOUT[s_page], NULL, 0);
        SetRect(&art, px(612), px(156), w - px(48), h - px(84));
        ui_art_panel(dc, &f, &art, TAB_ICON[s_page], PAGE_TITLE[s_page]);
        if (s_page == PAGE_NETWORK && syslink_shown() && su_rows[SU_SYSLINK].val[s_v[SU_SYSLINK]]) {
            RECT wr;                       /* no Recomp server answers a game with the consoles' key */
            SetRect(&wr, art.left + px(12), art.top + px(12), art.right - px(12), art.top + px(172));
            ui_warn_box(dc, &f, &wr, "PUBLIC SERVER HIDDEN",
                        "System Link is set to Xbox and xemu, so USA West Slayer and other Recomp servers do not show up. For public server play, change it to Recomp players and restart the game.");
        }
    }
    /* footer */
    {
        int bx = w - px(32), by = h - px(60), bh = px(40);
        static const int bw[B_COUNT] = { 170, 110, 110 };
        RECT st;
        for (i = B_COUNT - 1; i >= 0; i--) {
            SetRect(&s_btn_r[i], bx - px(bw[i]), by, bx, by + bh);
            ui_button(dc, &f, &s_btn_r[i], B_TXT[i], i == B_SAVE, s_hover_btn == i);
            bx -= px(bw[i]) + px(10);
        }
        SetRect(&st, px(36), by, bx - px(10), by + bh);
        SetRect(&s_upd_r, 0, 0, 0, 0);
        if (!s_status[0] && extras_status()[0])
            snprintf(s_status, sizeof s_status, "%s", extras_status());
        if (!s_listen && !s_status[0]) {
            UpdInfo u;
            upd_get(&u);
            if (u.state == UPD_AVAILABLE) {
                char t[320];
                snprintf(t, sizeof t, T("Version %s is available (you have %s)."), u.latest, H2N_VERSION);
                ui_update_banner(dc, &f, &st, t, 0, s_hover_upd, &s_upd_r);
                ui_fonts_free(&f);
                return;
            }
        }
        ui_text(dc, f.fine, s_listen ? RGB(247, 148, 29) : RGB(150, 178, 210), &st,
                s_listen ? "Press a key, mouse button or the wheel. Esc cancels, Delete clears."
                         : (s_status[0] ? s_status
                            : (s_page == PAGE_CONTROLS
                               ? "Click a box, then press a key or mouse button. Right-click a box to clear it."
                               : s_page == PAGE_EXTRAS ? "Your Map Pack disc's maps and bonus videos."
                               : s_page == PAGE_LIVE ? "Keys and the recovery number are never shown or logged."
                               : version_note())),
                DT_LEFT | DT_VCENTER | DT_WORDBREAK);
    }
    ui_fonts_free(&f);
}

/* ---- input ---------------------------------------------------------------- */

static int hit(int x, int y, int *row, int *col)
{
    POINT p;
    int i;
    p.x = x; p.y = y;
    for (i = 0; i < s_nhits; i++)
        if (PtInRect(&s_hits[i].r, p)) { *row = s_hits[i].row; *col = s_hits[i].col; return 1; }
    return 0;
}

static void step_option(int row, int dir)
{
    int id;
    if (opt_page() && row >= 0 && row < s_nids) {
        id = s_ids[row];
    } else if (s_page == PAGE_CONTROLS && row >= kb_action_count && row < kb_action_count + UI_MOUSE_ROWS) {
        id = SU_MOUSE_AIM + (row - kb_action_count);
    } else
        return;
    if (row_off(id))
        return;                     /* greyed: nothing to change (the help box says why) */
    s_v[id] = su_step(id, s_v[id], dir);
    if (id == SU_LANGUAGE) h2_tr_set(s_v[SU_LANGUAGE]);   /* this window at once; the game at its next start */
}

static void bind_key(const char *name)
{
    char show[32];
    int from;
    if (!s_listen || s_sel_row < 0)
        return;
    s_listen = 0;
    if (!name) {
        snprintf(s_status, sizeof s_status, "That key is kept for the game (Esc, F1, F9, Delete).");
        return;
    }
    from = kb_bind(&s_map, s_sel_row, s_sel_col, name);
    kb_display(name, show, sizeof show);
    if (from >= 0 && from != s_sel_row)
        snprintf(s_status, sizeof s_status, T("%s moved here from %s."), show, T(kb_actions[from].label));
    else
        snprintf(s_status, sizeof s_status, T("%s is now %s."), show, T(kb_actions[s_sel_row].label));
}

static int side_vk(int vk, LPARAM l)
{
    int ext = (int)((l >> 24) & 1);
    if (vk == VK_SHIFT)
        return MapVirtualKeyA((UINT)((l >> 16) & 0xFF), MAPVK_VSC_TO_VK_EX) == VK_RSHIFT ? VK_RSHIFT : VK_LSHIFT;
    if (vk == VK_CONTROL) return ext ? VK_RCONTROL : VK_LCONTROL;
    if (vk == VK_MENU) return ext ? VK_RMENU : VK_LMENU;
    return vk;
}

/* ---- Report a problem --------------------------------------------------------------------------------------------
 * Opens the logs folder with the newest log selected, and a new GitHub issue filled in with the game version and the
 * PC (after Marvel vs. Capcom 2's config.exe). The player describes the problem and drags the log onto the page
 * (GitHub needs a free account). RecompLauncher's own report button sends the same log without either. */
static void url_append(char *out, size_t n, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = strlen(out);
    for (; *s && o + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || strchr("-_.~", c)) {
            out[o++] = (char)c;
        } else {
            out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

static void reg_str(HKEY root, const char *key, const char *name, char *out, DWORD n)
{
    HKEY k;
    if (!RegOpenKeyExA(root, key, 0, KEY_READ, &k)) {
        if (RegQueryValueExA(k, name, NULL, NULL, (BYTE *)out, &n)) out[0] = 0;
        RegCloseKey(k);
    }
}

/* ---- System Link through Windows Firewall on every network (2026-12-10) ---------------------------------------------
 * Windows' first firewall prompt allows the game on private networks only and adds BLOCK rules for public ones, which
 * win over any allow rule; VPN adapters (ZeroTier, Hamachi, Radmin VPN...) are often public. So: the game's inbound
 * rules are replaced by one that allows it on every network. netsh through an elevated cmd (Windows asks for admin). */
static void fw_allow(HWND h)
{
    char root[MAX_PATH], exe[MAX_PATH], params[2048];
    SHELLEXECUTEINFOA se;
    DWORD code = 1;
    install_root(root, sizeof root);
    snprintf(exe, sizeof exe, "%s\\halo2_recomp.exe", root);
    snprintf(params, sizeof params,
             "/c netsh advfirewall firewall delete rule name=all dir=in program=\"%s\" >nul & "
             "netsh advfirewall firewall add rule name=\"Halo 2 Recomp\" dir=in action=allow program=\"%s\" "
             "enable=yes profile=any >nul", exe, exe);
    memset(&se, 0, sizeof se);
    se.cbSize = sizeof se;
    se.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    se.hwnd = h;
    se.lpVerb = "runas";
    se.lpFile = "cmd.exe";
    se.lpParameters = params;
    se.nShow = SW_HIDE;
    if (!ShellExecuteExA(&se) || !se.hProcess) {
        snprintf(s_fw_note, sizeof s_fw_note, "Not changed (admin was not allowed).");
        s_fw_failed = 1;
        return;
    }
    WaitForSingleObject(se.hProcess, 30000);
    GetExitCodeProcess(se.hProcess, &code);
    CloseHandle(se.hProcess);
    s_fw_failed = code != 0;
    snprintf(s_fw_note, sizeof s_fw_note, code == 0 ? "Allowed on every network." : "Windows Firewall did not take the rule.");
}

/* The report zip (2026-12-18): one file the player drags onto the issue instead of picking logs by hand. It holds the
 * newest 3 game logs (the problem may be in the run before the last), the crash report and dump when they are from the
 * last 7 days, and settings.ini with anything that could name a person or a place (addresses, peers, names) blanked.
 * Windows' own tar.exe (Windows 10 1803 and later) makes it; when that fails the newest log is selected as before. */
static int name_desc(const void *a, const void *b) { return strcmp((const char *)b, (const char *)a); }

static int recent_file(const char *path, int days)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    FILETIME now;
    ULARGE_INTEGER t, n;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) return 0;
    GetSystemTimeAsFileTime(&now);
    t.LowPart = a.ftLastWriteTime.dwLowDateTime; t.HighPart = a.ftLastWriteTime.dwHighDateTime;
    n.LowPart = now.dwLowDateTime; n.HighPart = now.dwHighDateTime;
    return n.QuadPart - t.QuadPart < (ULONGLONG)days * 864000000000ull;
}

static void settings_copy(const char *dst)
{
    char ini[MAX_PATH], line[512], key[512];
    FILE *in, *out;
    ini_path(ini, sizeof ini);
    if (!ini[0] || !(in = fopen(ini, "r"))) return;
    if (!(out = fopen(dst, "w"))) { fclose(in); return; }
    while (fgets(line, sizeof line, in)) {
        char *eq = strchr(line, '=');
        size_t i;
        if (eq) {
            snprintf(key, sizeof key, "%.*s", (int)(eq - line), line);
            for (i = 0; key[i]; i++) key[i] = (char)tolower((unsigned char)key[i]);
            if (strstr(key, "peer") || strstr(key, "addr") || strstr(key, "host") || strstr(key, "server") ||
                strstr(key, "name") || strstr(key, "ip") || strstr(key, "user") || strstr(key, "key")) {
                fprintf(out, "%s= (left out)\n", key);
                continue;
            }
        }
        fputs(line, out);
    }
    fclose(in);
    fclose(out);
}

/* the zip's path in `zip`, or 0 when it could not be made */
static int report_zip(const char *root, const char *logs, char *zip, size_t zn)
{
    static char names[64][MAX_PATH];
    char pat[MAX_PATH], cmd[8192], tar[MAX_PATH], bin[MAX_PATH], p[MAX_PATH], set[MAX_PATH], *sl;
    WIN32_FIND_DATAA fd;
    HANDLE f;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    SYSTEMTIME st;
    DWORD code = 1;
    int n = 0, i, keep, ok = 0;

    snprintf(pat, sizeof pat, "%s\\halo2-*.log", logs);
    if ((f = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do { if (n < 64) snprintf(names[n++], MAX_PATH, "%s", fd.cFileName); } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    if (!n) return 0;
    qsort(names, (size_t)n, MAX_PATH, name_desc);
    snprintf(pat, sizeof pat, "%s\\halo2-report-*.zip", logs);          /* one report zip at a time */
    if ((f = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do { snprintf(p, sizeof p, "%s\\%s", logs, fd.cFileName); DeleteFileA(p); } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    GetLocalTime(&st);
    snprintf(zip, zn, "%s\\halo2-report-%04u%02u%02u-%02u%02u%02u.zip", logs, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    snprintf(set, sizeof set, "%s\\settings-for-report.txt", logs);
    settings_copy(set);
    GetSystemDirectoryA(tar, sizeof tar);
    strncat(tar, "\\tar.exe", sizeof tar - strlen(tar) - 1);
    if (GetFileAttributesA(tar) == INVALID_FILE_ATTRIBUTES) { DeleteFileA(set); return 0; }
    h2_bin_path(root, "halo2_crash.log", bin, sizeof bin);
    if ((sl = strrchr(bin, '\\')) != NULL) *sl = 0;

    for (keep = n < 3 ? n : 3; keep >= 1 && !ok; keep = keep > 1 ? 1 : 0) {   /* 3 logs; just the newest if too big */
        snprintf(cmd, sizeof cmd, "\"%s\" -a -c -f \"%s\" -C \"%s\"", tar, zip, logs);
        for (i = 0; i < keep; i++) { strncat(cmd, " \"", sizeof cmd - strlen(cmd) - 1); strncat(cmd, names[i], sizeof cmd - strlen(cmd) - 1); strncat(cmd, "\"", sizeof cmd - strlen(cmd) - 1); }
        if (GetFileAttributesA(set) != INVALID_FILE_ATTRIBUTES) strncat(cmd, " settings-for-report.txt", sizeof cmd - strlen(cmd) - 1);
        {
            int first = 1;
            const char *crash[] = { "halo2_crash.log", "halo2_crash.dmp" };
            for (i = 0; i < 2; i++) {
                snprintf(p, sizeof p, "%s\\%s", bin, crash[i]);
                if (!recent_file(p, 7)) continue;
                if (first) { size_t l = strlen(cmd); snprintf(cmd + l, sizeof cmd - l, " -C \"%s\"", bin); first = 0; }
                strncat(cmd, " ", sizeof cmd - strlen(cmd) - 1);
                strncat(cmd, crash[i], sizeof cmd - strlen(cmd) - 1);
            }
        }
        memset(&si, 0, sizeof si); si.cb = sizeof si; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
        DeleteFileA(zip);
        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, logs, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 60000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
        {
            WIN32_FILE_ATTRIBUTE_DATA a;
            ok = code == 0 && GetFileAttributesExA(zip, GetFileExInfoStandard, &a) && a.nFileSizeLow > 0 &&
                 !a.nFileSizeHigh && a.nFileSizeLow < 24u * 1024 * 1024;           /* GitHub takes 25 MB */
        }
        if (keep == 1) break;
    }
    DeleteFileA(set);
    if (!ok) DeleteFileA(zip);
    return ok;
}

static void do_report(HWND h)
{
    char root[MAX_PATH], logs[MAX_PATH], newest[MAX_PATH] = "", pat[MAX_PATH], exe[MAX_PATH];
    char ver[32] = "?", cpu[96] = "?", gpu[128] = "?", osname[64] = "Windows", disp[16] = "", build[16] = "";
    char body[2048], url[8192], arg[MAX_PATH + 16], zip[MAX_PATH] = "", shown[MAX_PATH];
    int zipped;
    WIN32_FIND_DATAA fd;
    HANDLE f;
    DISPLAY_DEVICEA dev;
    MEMORYSTATUSEX ms;
    DWORD i, sz, hnd;

    install_root(root, sizeof root);
    h2_data_path(root, "", logs, sizeof logs);
    CreateDirectoryA(logs, NULL);
    h2_data_path(root, "logs", logs, sizeof logs);
    CreateDirectoryA(logs, NULL);
    snprintf(pat, sizeof pat, "%s\\halo2-*.log", logs);
    if ((f = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do { if (strcmp(fd.cFileName, newest) > 0) snprintf(newest, sizeof newest, "%s", fd.cFileName); }
        while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    /* the game's version, from halo2_recomp.exe beside this program */
    h2_bin_path(root, "halo2_recomp.exe", exe, sizeof exe);
    if ((sz = GetFileVersionInfoSizeA(exe, &hnd)) != 0) {
        void *vi = malloc(sz);
        VS_FIXEDFILEINFO *ff;
        UINT len;
        if (vi && GetFileVersionInfoA(exe, 0, sz, vi) && VerQueryValueA(vi, "\\", (void **)&ff, &len) && ff)
            snprintf(ver, sizeof ver, "%u.%u.%u", HIWORD(ff->dwFileVersionMS), LOWORD(ff->dwFileVersionMS),
                     HIWORD(ff->dwFileVersionLS));
        free(vi);
    }
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", cpu, sizeof cpu);
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "ProductName", osname, sizeof osname);
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion", disp, sizeof disp);
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuild", build, sizeof build);
    if (atoi(build) >= 22000 && !strncmp(osname, "Windows 10", 10)) osname[9] = '1';   /* 11 still says "10" there */
    memset(&dev, 0, sizeof dev);
    dev.cb = sizeof dev;
    for (i = 0; EnumDisplayDevicesA(NULL, i, &dev, 0); i++)
        if (dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) { snprintf(gpu, sizeof gpu, "%s", dev.DeviceString); break; }
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);

    zipped = newest[0] && report_zip(root, logs, zip, sizeof zip);
    {
        const char *b = strrchr(zip, '\\');
        snprintf(shown, sizeof shown, "%s", zipped ? (b ? b + 1 : zip) : newest[0] ? newest : "halo2-....log");
    }
    snprintf(body, sizeof body,
             "**What happened?**\n\n\n"
             "**What were you doing just before?** (a level, the menus, Xbox Live, changing settings...)\n\n\n"
             "**Log:** drag the selected file from the logs folder that just opened (%s) into this box.\n\n"
             "---\nGame %s | %s %s (build %s) | %s | %s | %llu GB\n",
             shown, ver, osname, disp, build, cpu, gpu,
             (unsigned long long)((ms.ullTotalPhys + (1ull << 29)) >> 30));
    strcpy(url, "https://github.com/dalves408/halo2-recomp/issues/new?title=");
    url_append(url, sizeof url, "Problem: ");
    strcat(url, "&body=");
    url_append(url, sizeof url, body);

    if (zipped) {
        snprintf(arg, sizeof arg, "/select,\"%s\"", zip);
        ShellExecuteA(h, "open", "explorer.exe", arg, NULL, SW_SHOWNORMAL);
    } else if (newest[0]) {
        snprintf(arg, sizeof arg, "/select,\"%s\\%s\"", logs, newest);
        ShellExecuteA(h, "open", "explorer.exe", arg, NULL, SW_SHOWNORMAL);
    } else {
        ShellExecuteA(h, "open", logs, NULL, NULL, SW_SHOWNORMAL);
    }
    ShellExecuteA(h, "open", url, NULL, NULL, SW_SHOWNORMAL);
    MessageBoxA(h, zipped
                ? "Two windows opened:\n\n"
                  "  - your logs folder, with a report zip selected (your last 3 game logs, any crash report from this "
                  "week, and your settings)\n"
                  "  - a new problem report on GitHub (it needs a free GitHub account)\n\n"
                  "Say what happened, then drag the selected zip onto the report and submit it.\n\n"
                  "Report right after the problem, so it is in the logs. The zip holds no personal information: your "
                  "Windows user name is blanked out in the logs, and addresses and names are left out of the settings.\n\n"
                  "Using RecompLauncher? Its own report button sends the log for you."
                : newest[0]
                ? "Two windows opened:\n\n"
                  "  - your logs folder, with the newest log selected\n"
                  "  - a new problem report on GitHub (it needs a free GitHub account)\n\n"
                  "Say what happened, then drag the selected log file onto the report and submit it.\n\n"
                  "The log is from the last time the game ran, so report right after the problem. It holds no personal "
                  "information: your Windows user name is blanked out.\n\n"
                  "Using RecompLauncher? Its own report button sends the log for you."
                : "Your logs folder and a new problem report on GitHub opened. There is no log yet: play until the problem "
                  "happens, then click Report a problem again.",
                "Halo 2 Recomp", MB_ICONINFORMATION);
    snprintf(s_status, sizeof s_status, "The logs folder and the problem report page opened.");
}

static void refresh(HWND h) { InvalidateRect(h, NULL, FALSE); }

/* The texture pack's download: repaint its progress, and say when it is in. */
static void tex_job_tick(HWND h)
{
    int st = tj_state();
    if (st == TJ_RUNNING) { if (s_page == PAGE_GRAPHICS) refresh(h); return; }
    KillTimer(h, 7);
    if (st == TJ_DONE)
        snprintf(s_status, sizeof s_status, "%s", hires_installed()
                 ? T("The hi-res texture pack is installed. The game uses it the next time it starts.")
                 : T("The pack was installed, but no textures were found in the game folder."));
    else if (st == TJ_FAILED || st == TJ_STOPPED)
        tj_text(s_status, sizeof s_status);
    refresh(h);
}

static void tex_job_toggle(HWND h)
{
    char root[MAX_PATH];
    if (tj_state() == TJ_RUNNING) {
        tj_stop();
        snprintf(s_status, sizeof s_status, "%s", T("Stopping. The download so far is kept."));
    } else {
        install_root(root, sizeof root);
        tj_start(root);
        SetTimer(h, 7, 250, NULL);
        snprintf(s_status, sizeof s_status, "%s",
                 T("Downloading the hi-res texture pack. You can keep changing settings meanwhile."));
    }
    refresh(h);
}

/* A copy from the Map Pack disc, a re-encode or the texture download still running: stop it first? */
static int ok_to_close(HWND h)
{
    if (vj_running()) {
        if (MessageBoxA(h, "A voice pack is still being copied. Stop it and close?", "Halo 2 Recomp",
                        MB_YESNO | MB_ICONQUESTION) != IDYES)
            return 0;
        vj_cancel();
    }
    if (tj_state() == TJ_RUNNING
        && MessageBoxA(h, "The hi-res texture pack is still downloading or installing. Close anyway?\n\n"
                          "The download so far is kept; the next run resumes it.", "Halo 2 Recomp",
                       MB_YESNO | MB_ICONQUESTION) != IDYES)
        return 0;
    if (!extras_busy()) return 1;
    if (MessageBoxA(h, "The Map Pack disc is still being copied, or the videos re-encoded. Stop it and close?",
                    "Halo 2 Recomp", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return 0;
    extras_cancel();
    return 1;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: {
        char root[MAX_PATH];
        load_all(0);
        set_page(s_page);               /* DISPLAY, or the page asked for (-extras) */
        install_root(root, sizeof root);
        upd_start(root);                  /* quiet; at most once every 2 hours */
        extras_init(h, root);
        vj_init(h, root);
        id_init(h, root, ID_KEY_EDIT);    /* the XBOX LIVE tab: what Insignia Setup saved */
        if (!h2_dev_layout()) {           /* Insignia Setup.exe is this tab from 1.1.8: an update by the updater
                                           * (the ZIP) leaves the old one behind, Setup deletes it */
            char old[MAX_PATH];
            h2_bin_path(root, "Insignia Setup.exe", old, sizeof old);
            DeleteFileA(old);
        }
        s_key_brush = CreateSolidBrush(RGB(4, 16, 36));
        key_box_place();
        DragAcceptFiles(h, TRUE);         /* a Map Pack disc image dropped on the window: the EXTRAS form's disc */
        SetTimer(h, 1, 500, NULL);
        return 0;
    }
    case WM_TIMER: {
        UpdInfo u;
        if (w == 7) { tex_job_tick(h); return 0; }
        upd_get(&u);
        if (u.state != s_upd_state) { s_upd_state = u.state; refresh(h); }
        if (u.state != UPD_CHECKING) KillTimer(h, 1);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT cr;
        HDC dc = BeginPaint(h, &ps), mem;
        HBITMAP bm;
        HGDIOBJ old;
        GetClientRect(h, &cr);
        mem = CreateCompatibleDC(dc);
        bm = CreateCompatibleBitmap(dc, cr.right, cr.bottom);
        old = SelectObject(mem, bm);
        if (extras_playing()) extras_draw_player(mem, &cr);   /* a bonus video, in this window */
        else draw(mem, cr.right, cr.bottom);
        BitBlt(dc, 0, 0, cr.right, cr.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bm);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l), row = -1, col = -1, b = -1, t = -1, i;
        POINT p;
        TRACKMOUSEEVENT tme;
        if (extras_playing()) { extras_player_mouse(0); return 0; }
        p.x = x; p.y = y;
        hit(x, y, &row, &col);
        if (opt_page() && row < 0)
            for (i = 0; i < s_nids; i++) {
                RECT r;
                video_row_rect(i, &r);
                if (PtInRect(&r, p)) row = i;
            }
        if (opt_page() && row >= 0) s_help_row = row;
        for (i = 0; i < B_COUNT; i++) if (PtInRect(&s_btn_r[i], p)) b = i;
        for (i = 0; i < PAGE_COUNT; i++) if (PtInRect(&s_tab_r[i], p)) t = i;
        if (s_page == PAGE_EXTRAS && extras_hover(x, y)) refresh(h);
        if (s_page == PAGE_LIVE) {
            int hb = -1;
            for (i = 0; i < IDB_COUNT; i++) if (PtInRect(&s_idb_r[i], p)) hb = i;
            if (hb != s_hover_idb) { s_hover_idb = hb; refresh(h); }
        }
        if (row != s_hover_row || col != s_hover_col || b != s_hover_btn || t != s_hover_tab ||
            PtInRect(&s_upd_r, p) != s_hover_upd || PtInRect(&s_report_r, p) != s_hover_report ||
            PtInRect(&s_dl_r, p) != s_hover_dl) {
            s_hover_row = row; s_hover_col = col; s_hover_btn = b; s_hover_tab = t;
            s_hover_dl = PtInRect(&s_dl_r, p);
            s_hover_upd = PtInRect(&s_upd_r, p);
            s_hover_report = PtInRect(&s_report_r, p);
            refresh(h);
        }
        memset(&tme, 0, sizeof tme);
        tme.cbSize = sizeof tme; tme.dwFlags = TME_LEAVE; tme.hwndTrack = h;
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        s_hover_row = s_hover_col = s_hover_btn = s_hover_tab = -1;
        refresh(h);
        return 0;
    case WM_LBUTTONDBLCLK:
        if (extras_playing()) { extras_player_mouse(1); return 0; }
        m = WM_LBUTTONDOWN;          /* elsewhere a second click, as before CS_DBLCLKS */
        /* fall through */
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN: {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l), row, col, i;
        POINT p;
        if (extras_playing()) return m == WM_XBUTTONDOWN ? TRUE : 0;   /* the video has the window */
        if (s_listen) {
            int vk = m == WM_LBUTTONDOWN ? 1 : m == WM_RBUTTONDOWN ? 2 : m == WM_MBUTTONDOWN ? 4
                   : (GET_XBUTTON_WPARAM(w) == XBUTTON1 ? 5 : 6);
            bind_key(kb_name_from_vk(vk));
            refresh(h);
            return m == WM_XBUTTONDOWN ? TRUE : 0;
        }
        p.x = x; p.y = y;
        if (m == WM_LBUTTONDOWN && PtInRect(&s_dl_r, p)) {
            if (s_page == PAGE_NETWORK) { fw_allow(h); refresh(h); }
            else if (s_page == PAGE_GAMEPLAY) { vj_click(h); refresh(h); }
            else tex_job_toggle(h);
            return 0;
        }
        if (m == WM_LBUTTONDOWN && PtInRect(&s_report_r, p)) {
            do_report(h);
            refresh(h);
            return 0;
        }
        if (m == WM_LBUTTONDOWN && PtInRect(&s_upd_r, p)) {
            char root[MAX_PATH], self[MAX_PATH];
            install_root(root, sizeof root);
            GetModuleFileNameA(NULL, self, sizeof self);
            if (upd_launch(root, self))
                DestroyWindow(h);         /* the updater takes over and opens Config.exe again */
            else {
                snprintf(s_status, sizeof s_status, "The update could not start. Try again later.");
                refresh(h);
            }
            return 0;
        }
        if (m == WM_LBUTTONDOWN) {
            for (i = 0; i < PAGE_COUNT; i++)
                if (PtInRect(&s_tab_r[i], p) && s_page != i) {
                    set_page(i);
                    refresh(h);
                    return 0;
                }
            for (i = 0; i < B_COUNT; i++)
                if (PtInRect(&s_btn_r[i], p)) {
                    if (i == B_RESET) {
                        load_all(1);
                        snprintf(s_status, sizeof s_status, "Defaults restored. Save to keep them.");
                    } else if (i == B_SAVE) {
                        if (!ok_to_close(h)) return 0;
                        if (id_unsaved()) id_save();        /* this SAVE closes the window: keep the identity too */
                        if (!id_unsaved() && save_all(h)) DestroyWindow(h);
                        return 0;
                    } else {
                        if (ok_to_close(h)) DestroyWindow(h);
                        return 0;
                    }
                    refresh(h);
                    return 0;
                }
        }
        if (m == WM_LBUTTONDOWN && s_page == PAGE_LIVE && live_click(x, y)) {
            s_status[0] = 0;
            refresh(h);
            return 0;
        }
        if (m == WM_LBUTTONDOWN && s_page == PAGE_EXTRAS) {
            s_status[0] = 0;
            if (extras_click(h, x, y)) { refresh(h); return 0; }
        }
        if (hit(x, y, &row, &col)) {
            s_status[0] = 0;
            if (col != UI_HIT_BUTTON) s_clear_armed = 0;
            if (col == UI_HIT_BUTTON) {                 /* Clear All: the second click does it, SAVE keeps it */
                if (m == WM_LBUTTONDOWN) {
                    if (s_clear_armed) kb_clear_all(&s_map);
                    snprintf(s_status, sizeof s_status, "%s", s_clear_armed
                             ? "Every key is cleared. The arrows, Enter, Space and Backspace still work the menus."
                             : "Press Clear All again to take every key off every action.");
                    s_clear_armed = !s_clear_armed;
                }
            } else if (col == UI_HIT_PREV || col == UI_HIT_NEXT) {
                if (m == WM_LBUTTONDOWN) step_option(row, col == UI_HIT_NEXT ? 1 : -1);
            } else if (m == WM_LBUTTONDOWN) {
                s_sel_row = row; s_sel_col = col; s_listen = 1;
                SetFocus(h);
            } else if (m == WM_RBUTTONDOWN) {
                kb_clear(&s_map, row, col);
                s_sel_row = row; s_sel_col = col;
            }
            refresh(h);
        }
        return m == WM_XBUTTONDOWN ? TRUE : 0;
    }
    case WM_MOUSEWHEEL:
        if (extras_playing()) return 0;
        if (s_listen) {
            bind_key(kb_name_from_vk(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 0x0E : 0x0F));
            refresh(h);
        }
        return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (m == WM_KEYDOWN && extras_key((int)w)) return 0;   /* a bonus video playing here */
        if (s_listen) {
            if (w == VK_ESCAPE) { s_listen = 0; s_status[0] = 0; }
            else if (w == VK_DELETE) {
                kb_clear(&s_map, s_sel_row, s_sel_col);
                s_listen = 0;
                s_status[0] = 0;
            } else if (w != VK_LWIN && w != VK_RWIN && w != VK_APPS)
                bind_key(kb_name_from_vk(side_vk((int)w, l)));
            refresh(h);
            return 0;
        }
        if (w == VK_ESCAPE) { if (ok_to_close(h)) DestroyWindow(h); return 0; }
        if (m == WM_SYSKEYDOWN) break;
        return 0;
    case WM_SYSCHAR:
        if (s_listen) return 0;
        break;
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)l;
        s_scale = HIWORD(w) / 96.0f;
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        key_box_place();
        refresh(h);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(w) == ID_KEY_EDIT && HIWORD(w) == EN_CHANGE) { id_key_changed(); refresh(h); }
        return 0;
    case WM_CTLCOLOREDIT:
        if ((HWND)l == id_key_edit()) {       /* the key box, in the field's colours */
            SetTextColor((HDC)w, RGB(242, 246, 251));
            SetBkColor((HDC)w, RGB(4, 16, 36));
            return (LRESULT)s_key_brush;
        }
        break;
    case WM_DROPFILES: {
        char path[MAX_PATH];
        if (DragQueryFileA((HDROP)w, 0, path, sizeof path) && !extras_busy() && !extras_playing()) {
            extras_set_disc(path);
            if (s_page != PAGE_EXTRAS) set_page(PAGE_EXTRAS);
            s_status[0] = 0;
            refresh(h);
        }
        DragFinish((HDROP)w);
        return 0;
    }
    case WM_APP_EXTRAS:              /* a copy or re-encode moved on */
        s_status[0] = 0;
        refresh(h);
        return 0;
    case WM_APP_VOICES: {            /* a voice pack is copied: the Language row goes to it */
        int lang = vj_moved(h);
        if (lang >= 0) {
            s_v[SU_LANGUAGE] = lang;
            h2_tr_set(lang);
            snprintf(s_status, sizeof s_status, "%s", T("The voice pack is installed. SAVE to play in this language."));
        }
        refresh(h);
        return 0;
    }
    case WM_CLOSE:
        if (ok_to_close(h)) DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        extras_stop();
        extras_cancel();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    WNDCLASSA wc;
    HWND w;
    MSG msg;
    RECT r;
    HDC dc;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    (void)prev;
    if (cmd && strstr(cmd, "-extras")) s_page = PAGE_EXTRAS;      /* from the game: a server's map this install lacks */
    if (id_cli_wanted())
        return id_cli();                  /* the old Insignia Setup command line: --eeprom --bios --mcpx ... */
    SetProcessDPIAware();
    dc = GetDC(NULL);
    s_scale = GetDeviceCaps(dc, LOGPIXELSY) / 96.0f;
    ReleaseDC(NULL, dc);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.style = CS_DBLCLKS;                                    /* a double-click: a video full screen */
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.hIcon = LoadIconA(inst, MAKEINTRESOURCEA(1));          /* res/halo2.ico */
    wc.lpszClassName = "Halo2NativeConfig";
    RegisterClassA(&wc);
    SetRect(&r, 0, 0, px(BASE_W), px(BASE_H));
    AdjustWindowRect(&r, style, FALSE);
    w = CreateWindowExA(0, "Halo2NativeConfig", "Halo 2 Native - Settings", style,
                        CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                        NULL, NULL, inst, NULL);
    if (!w)
        return 1;
    ShowWindow(w, show);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return (int)msg.wParam;
}
