/*
 * halo_ui.c -- see halo_ui.h. Plain GDI, so the same code draws Config.exe's
 * window and the game's F1 overlay.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "halo_ui.h"
#include "h2_lang.h"

/* The manuals' palette. */
#define C_BG_TOP    RGB(14, 52, 104)
#define C_BG_MID    RGB(8, 33, 72)
#define C_BG_BOT    RGB(3, 13, 32)
#define C_STREAK    RGB(18, 58, 112)
#define C_BAND      RGB(16, 62, 122)
#define C_BAND_EDGE RGB(70, 140, 214)
#define C_PANEL     RGB(6, 24, 54)
#define C_EDGE      RGB(38, 92, 156)
#define C_LIT       RGB(20, 74, 140)
#define C_LIT_EDGE  RGB(130, 206, 255)
#define C_WHITE     RGB(242, 246, 251)
#define C_TEXT      RGB(210, 224, 240)
#define C_DIM       RGB(120, 150, 186)
#define C_CYAN      RGB(130, 206, 255)
#define C_YELLOW    RGB(236, 214, 96)
#define C_ORANGE    RGB(247, 148, 29)
#define C_LISTEN    RGB(70, 40, 6)
#define C_OFF_TEXT  RGB(92, 116, 148)   /* a setting that can't be changed now */
#define C_TRACE     RGB(17, 54, 102)    /* the background's Forerunner-style lines */

int ui_px(const UiFonts *f, int v) { return (int)(v * f->s + 0.5f); }

static int CALLBACK has_face_cb(const LOGFONTA *lf, const TEXTMETRICA *tm, DWORD type, LPARAM l)
{
    (void)lf; (void)tm; (void)type;
    *(int *)l = 1;
    return 0;
}

static const char *face(void)
{
    static const char *pick;
    if (!pick) {
        LOGFONTA lf;
        HDC dc = GetDC(NULL);
        int found = 0;
        memset(&lf, 0, sizeof lf);
        lf.lfCharSet = DEFAULT_CHARSET;
        strcpy(lf.lfFaceName, "Bahnschrift");      /* Windows 10 and later: close to the manuals' type */
        EnumFontFamiliesExA(dc, &lf, has_face_cb, (LPARAM)&found, 0);
        ReleaseDC(NULL, dc);
        pick = found ? "Bahnschrift" : "Segoe UI";
    }
    return pick;
}

static HFONT mkfont(int px, int weight)
{
    return CreateFontA(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, 0,
                       CLEARTYPE_QUALITY, 0, face());
}

void ui_fonts_make(UiFonts *f, float scale)
{
    if (scale < 0.5f) scale = 0.5f;
    f->s = scale;
    f->title = mkfont(ui_px(f, 26), FW_BOLD);
    f->head = mkfont(ui_px(f, 17), FW_BOLD);
    f->body = mkfont(ui_px(f, 14), FW_NORMAL);
    f->fine = mkfont(ui_px(f, 12), FW_NORMAL);
    f->key = mkfont(ui_px(f, 12), FW_SEMIBOLD);
}

void ui_fonts_free(UiFonts *f)
{
    DeleteObject(f->title); DeleteObject(f->head); DeleteObject(f->body);
    DeleteObject(f->fine); DeleteObject(f->key);
    memset(f, 0, sizeof *f);
}

static COLORREF lerp(COLORREF a, COLORREF b, int t, int n)
{
    if (n <= 0) return a;
    return RGB(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t / n,
               GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t / n,
               GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t / n);
}

void ui_background(HDC dc, const RECT *r)
{
    int h = r->bottom - r->top, w = r->right - r->left, y, mid = h * 2 / 5;
    HPEN pen, old;
    for (y = 0; y < h; y += 2) {
        RECT b;
        HBRUSH br = CreateSolidBrush(y < mid ? lerp(C_BG_TOP, C_BG_MID, y, mid)
                                             : lerp(C_BG_MID, C_BG_BOT, y - mid, h - mid));
        SetRect(&b, r->left, r->top + y, r->right, r->top + y + 2);
        FillRect(dc, &b, br);
        DeleteObject(br);
    }
    /* The faint sweeping arcs behind the manuals' text. */
    pen = CreatePen(PS_SOLID, 2, C_STREAK);
    old = (HPEN)SelectObject(dc, pen);
    SelectObject(dc, GetStockObject(NULL_BRUSH));
    Arc(dc, r->left - w / 3, r->top + h / 5, r->left + w * 4 / 3, r->top + h * 2,
        r->right, r->top + h / 3, r->left, r->top + h / 2);
    Arc(dc, r->left - w / 2, r->top + h / 3, r->left + w * 5 / 4, r->top + h * 9 / 4,
        r->right, r->top + h / 2, r->left, r->top + h * 3 / 4);
    SelectObject(dc, old);
    DeleteObject(pen);
    {   /* Forerunner-style traces: lines that run in, step at 45 degrees and end in a small square */
        static const signed char tr[][8] = {          /* x0 y0 (from the edge), run, step, run2, side, -, - */
            { 0, 30, 6, 4, 9, 1 }, { 0, 33, 4, 4, 6, 1 }, { 0, 62, 9, 3, 6, 1 },
            { 0, 70, 5, 5, 6, 0 }, { 0, 74, 3, 5, 4, 0 }, { 0, 18, 7, 3, 5, 0 },
        };
        int u = w / 96 > 1 ? w / 96 : 1, i;
        pen = CreatePen(PS_SOLID, u / 4 > 1 ? u / 4 : 1, C_TRACE);
        old = (HPEN)SelectObject(dc, pen);
        for (i = 0; i < (int)(sizeof tr / sizeof tr[0]); i++) {
            int s = tr[i][5] ? -1 : 1, x = tr[i][5] ? r->right : r->left, y = r->top + h * tr[i][1] / 100;
            POINT p[4];
            RECT q;
            HBRUSH b;
            p[0].x = x; p[0].y = y;
            p[1].x = x + s * tr[i][2] * u; p[1].y = y;
            p[2].x = p[1].x + s * tr[i][3] * u; p[2].y = y + tr[i][3] * u;
            p[3].x = p[2].x; p[3].y = p[2].y + tr[i][4] * u;
            Polyline(dc, p, 4);
            SetRect(&q, p[3].x - u / 2, p[3].y, p[3].x + u / 2 + 1, p[3].y + u + 1);
            b = CreateSolidBrush(C_TRACE);
            FillRect(dc, &q, b);
            DeleteObject(b);
        }
        SelectObject(dc, old);
        DeleteObject(pen);
    }
}

void ui_chamfer(HDC dc, const RECT *r, int c, COLORREF fill, COLORREF border)
{
    POINT p[6];
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    p[0].x = r->left + c;  p[0].y = r->top;
    p[1].x = r->right - 1; p[1].y = r->top;
    p[2].x = r->right - 1; p[2].y = r->bottom - 1 - c;
    p[3].x = r->right - 1 - c; p[3].y = r->bottom - 1;
    p[4].x = r->left;      p[4].y = r->bottom - 1;
    p[5].x = r->left;      p[5].y = r->top + c;
    Polygon(dc, p, 6);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

/* ---- text in the menus' language (h2_lang.h) --------------------------------
 * Every string drawn here goes through the language table first, then is drawn as UTF-16. Bahnschrift has no
 * Japanese, Korean or Chinese, so text with those is drawn in a font of the same size and weight that has them:
 * Malgun Gothic for Hangul, Yu Gothic UI for kana (and for kanji while the menus are Japanese), Microsoft JhengHei
 * UI for Traditional Chinese -- all part of Windows 10 and later. */
static int face_exists(const char *name)
{
    LOGFONTA lf;
    HDC dc = GetDC(NULL);
    int found = 0;
    memset(&lf, 0, sizeof lf);
    lf.lfCharSet = DEFAULT_CHARSET;
    strncpy(lf.lfFaceName, name, LF_FACESIZE - 1);
    EnumFontFamiliesExA(dc, &lf, has_face_cb, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}

static const char *cjk_face(const WCHAR *w, int n)
{
    static int ja = -1, ko = -1, zh = -1;
    int i, hangul = 0, kana = 0, han = 0;
    for (i = 0; i < n; i++) {
        WCHAR c = w[i];
        if ((c >= 0xAC00 && c <= 0xD7A3) || (c >= 0x1100 && c <= 0x11FF) || (c >= 0x3130 && c <= 0x318F)) hangul = 1;
        else if (c >= 0x3040 && c <= 0x30FF) kana = 1;
        else if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x3000 && c <= 0x303F)
                 || (c >= 0xFF00 && c <= 0xFFEF)) han = 1;
    }
    if (hangul) {
        if (ko < 0) ko = face_exists("Malgun Gothic");
        return ko ? "Malgun Gothic" : "Gulim";
    }
    if (kana || (han && h2_tr_lang() == H2_LANG_JA)) {
        if (ja < 0) ja = face_exists("Yu Gothic UI");
        return ja ? "Yu Gothic UI" : "Meiryo UI";
    }
    if (han) {
        if (zh < 0) zh = face_exists("Microsoft JhengHei UI");
        return zh ? "Microsoft JhengHei UI" : "PMingLiU";
    }
    return NULL;
}

/* s translated and widened; *alt is a font for its script when the menus' own has none (delete it after) */
static int prep_text(HFONT font, const char *s, WCHAR *w, int cap, HFONT *alt)
{
    const char *face;
    int n;
    *alt = NULL;
    s = h2_tr(s ? s : "");
    n = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap);
    if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, s, -1, w, cap);
    if (n <= 0) { w[0] = 0; return 0; }
    n--;
    if ((face = cjk_face(w, n)) != NULL) {
        LOGFONTA lf;
        if (GetObjectA(font, sizeof lf, &lf)) {
            memset(lf.lfFaceName, 0, sizeof lf.lfFaceName);
            strncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
            lf.lfCharSet = DEFAULT_CHARSET;
            *alt = CreateFontIndirectA(&lf);
        }
    }
    return n;
}

void ui_text(HDC dc, HFONT font, COLORREF color, const RECT *r, const char *s, UINT fmt)
{
    RECT t = *r;
    WCHAR w[1024];
    HFONT alt;
    HGDIOBJ o;
    int n = prep_text(font, s, w, 1024, &alt);
    o = SelectObject(dc, alt ? alt : font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, w, n, &t, fmt | DT_NOPREFIX);
    SelectObject(dc, o);
    if (alt) DeleteObject(alt);
}

int ui_text_width(HDC dc, HFONT font, const char *s)
{
    SIZE sz = { 0, 0 };
    WCHAR w[1024];
    HFONT alt;
    HGDIOBJ o;
    int n = prep_text(font, s, w, 1024, &alt);
    o = SelectObject(dc, alt ? alt : font);
    GetTextExtentPoint32W(dc, w, n, &sz);
    SelectObject(dc, o);
    if (alt) DeleteObject(alt);
    return sz.cx;
}

static int text_w(HDC dc, HFONT font, const char *s) { return ui_text_width(dc, font, s); }

static void hline(HDC dc, int x0, int x1, int y, COLORREF c, int width)
{
    HPEN pen = CreatePen(PS_SOLID, width, c);
    HGDIOBJ o = SelectObject(dc, pen);
    MoveToEx(dc, x0, y, NULL);
    LineTo(dc, x1, y);
    SelectObject(dc, o);
    DeleteObject(pen);
}

static void square(HDC dc, int x, int y, int s, COLORREF c)
{
    RECT r;
    HBRUSH b = CreateSolidBrush(c);
    SetRect(&r, x, y, x + s, y + s);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

void ui_header(HDC dc, const UiFonts *f, const RECT *band, const char *title,
               const char *const *tabs, int ntabs, int active, int tabs_focused,
               int legend, RECT *tab_rects)
{
    RECT r = *band, t;
    int x, i, pad = ui_px(f, 18);
    ui_chamfer(dc, &r, ui_px(f, 22), C_BAND, C_BAND_EDGE);
    hline(dc, r.left + ui_px(f, 22), r.right, r.bottom + ui_px(f, 3), C_EDGE, 1);
    SetRect(&t, r.left + pad + ui_px(f, 8), r.top, r.right, r.bottom);
    {   /* the ring: an ellipse seen edge-on, lit on its near side */
        int cx = t.left + ui_px(f, 17), cy = (r.top + r.bottom) / 2, rw = ui_px(f, 17), rh = ui_px(f, 7);
        HPEN p1 = CreatePen(PS_SOLID, ui_px(f, 3) > 1 ? ui_px(f, 3) : 2, RGB(50, 110, 180));
        HPEN p2 = CreatePen(PS_SOLID, ui_px(f, 2) > 1 ? ui_px(f, 2) : 1, C_CYAN);
        HGDIOBJ op = SelectObject(dc, p1), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Ellipse(dc, cx - rw, cy - rh, cx + rw, cy + rh);
        SelectObject(dc, p2);
        Arc(dc, cx - rw, cy - rh, cx + rw, cy + rh, cx + rw, cy, cx - rw, cy);   /* the lower (near) half */
        SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(p1); DeleteObject(p2);
        t.left += ui_px(f, 44);
    }
    ui_text(dc, f->title, C_WHITE, &t, title, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    x = t.left + text_w(dc, f->title, title) + ui_px(f, 34);
    for (i = 0; i < ntabs; i++) {
        int w = text_w(dc, f->head, tabs[i]) + ui_px(f, 36);
        RECT tr;
        SetRect(&tr, x, r.top + ui_px(f, 12), x + w, r.bottom - ui_px(f, 12));
        if (i == active)
            ui_chamfer(dc, &tr, ui_px(f, 8), C_LIT, tabs_focused ? C_LIT_EDGE : C_BAND_EDGE);
        ui_text(dc, f->head, i == active ? C_WHITE : C_DIM, &tr, tabs[i],
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (tab_rects) tab_rects[i] = tr;
        x += w + ui_px(f, 6);
    }
    if (legend) {
        int s = ui_px(f, 10), y0 = r.top + (r.bottom - r.top) / 2 - ui_px(f, 15), lx = r.right - ui_px(f, 130);
        RECT lr;
        square(dc, lx, y0 + ui_px(f, 4), s, C_YELLOW);
        SetRect(&lr, lx + s + ui_px(f, 8), y0, r.right, y0 + ui_px(f, 18));
        ui_text(dc, f->fine, C_YELLOW, &lr, "Single wield", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        square(dc, lx, y0 + ui_px(f, 22), s, C_ORANGE);
        SetRect(&lr, lx + s + ui_px(f, 8), y0 + ui_px(f, 18), r.right, y0 + ui_px(f, 36));
        ui_text(dc, f->fine, C_ORANGE, &lr, "Dual wield", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
}

static void tri(HDC dc, int cx, int cy, int s, int dir, COLORREF c)
{
    POINT p[3];
    HBRUSH b = CreateSolidBrush(c);
    HPEN pen = CreatePen(PS_SOLID, 1, c);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, pen);
    p[0].x = cx + dir * s; p[0].y = cy;
    p[1].x = cx - dir * s; p[1].y = cy - s;
    p[2].x = cx - dir * s; p[2].y = cy + s;
    Polygon(dc, p, 3);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(b); DeleteObject(pen);
}

static void spinner(HDC dc, const UiFonts *f, const RECT *box, const char *value, int lit,
                    RECT *left, RECT *right)
{
    RECT l, rr, v;
    int a = box->bottom - box->top;
    ui_chamfer(dc, box, ui_px(f, 6), lit ? C_LIT : C_PANEL, lit ? C_LIT_EDGE : C_EDGE);
    SetRect(&l, box->left, box->top, box->left + a, box->bottom);
    SetRect(&rr, box->right - a, box->top, box->right, box->bottom);
    tri(dc, (l.left + l.right) / 2, (l.top + l.bottom) / 2, ui_px(f, 4), -1, lit ? C_CYAN : C_DIM);
    tri(dc, (rr.left + rr.right) / 2, (rr.top + rr.bottom) / 2, ui_px(f, 4), 1, lit ? C_CYAN : C_DIM);
    SetRect(&v, l.right, box->top, rr.left, box->bottom);
    ui_text(dc, f->key, C_WHITE, &v, value, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (left) *left = l;
    if (right) *right = rr;
}

void ui_option_row(HDC dc, const UiFonts *f, const RECT *row, const char *label, const char *value,
                   int selected, int hover, RECT *left, RECT *right)
{
    ui_setting_row(dc, f, row, label, value, selected, hover, 0, left, right);
}

void ui_next_start_mark(HDC dc, const UiFonts *f, int cx, int cy, COLORREF c)
{
    int r = ui_px(f, 6);
    HPEN pen = CreatePen(PS_SOLID, ui_px(f, 2) > 1 ? ui_px(f, 2) : 1, c);
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Ellipse(dc, cx - r, cy - r, cx + r + 1, cy + r + 1);       /* a clock: "later" */
    MoveToEx(dc, cx, cy, NULL); LineTo(dc, cx, cy - r * 3 / 5);
    MoveToEx(dc, cx, cy, NULL); LineTo(dc, cx + r / 2, cy);
    SelectObject(dc, op); SelectObject(dc, ob);
    DeleteObject(pen);
}

void ui_setting_row(HDC dc, const UiFonts *f, const RECT *row, const char *label, const char *value,
                    int selected, int hover, int flags, RECT *left, RECT *right)
{
    RECT lr = *row, box;
    int bw = (row->right - row->left) * 45 / 100, off = flags & UI_ROW_OFF;
    if (selected || hover) {
        RECT hl = *row;
        ui_chamfer(dc, &hl, ui_px(f, 6), selected ? RGB(10, 40, 84) : RGB(8, 32, 68),
                   selected ? C_EDGE : RGB(8, 32, 68));
    }
    lr.left += ui_px(f, 12);
    lr.right = row->right - bw - ui_px(f, 8) - (flags & UI_ROW_NEXT_START ? ui_px(f, 22) : 0);
    ui_text(dc, f->body, off ? C_OFF_TEXT : (selected ? C_WHITE : C_TEXT), &lr, label,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (flags & UI_ROW_NEXT_START) {
        int tw = text_w(dc, f->body, label);
        if (tw > lr.right - lr.left) tw = lr.right - lr.left;
        ui_next_start_mark(dc, f, lr.left + tw + ui_px(f, 14), (row->top + row->bottom) / 2,
                           off ? C_OFF_TEXT : C_YELLOW);
    }
    SetRect(&box, row->right - bw, row->top + ui_px(f, 2), row->right - ui_px(f, 4), row->bottom - ui_px(f, 2));
    if (off) {                              /* no arrows: nothing to change now */
        ui_chamfer(dc, &box, ui_px(f, 6), RGB(5, 18, 40), RGB(26, 56, 96));
        ui_text(dc, f->key, C_OFF_TEXT, &box, value, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (left) SetRectEmpty(left);
        if (right) SetRectEmpty(right);
    } else
        spinner(dc, f, &box, value, selected || hover, left, right);
}

void ui_button(HDC dc, const UiFonts *f, const RECT *r, const char *text, int selected, int hover)
{
    ui_chamfer(dc, r, ui_px(f, 8), selected || hover ? C_LIT : C_PANEL,
               selected ? C_LIT_EDGE : (hover ? C_CYAN : C_EDGE));
    ui_text(dc, f->head, selected || hover ? C_WHITE : C_TEXT, r, text,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

void ui_section(HDC dc, const UiFonts *f, const RECT *row, const char *text)
{
    RECT r = *row;
    int w;
    r.left += ui_px(f, 4);
    ui_text(dc, f->head, C_WHITE, &r, text, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
    w = text_w(dc, f->head, text);
    hline(dc, r.left + w + ui_px(f, 10), row->right, r.bottom - ui_px(f, 7), C_EDGE, 1);
}

void ui_update_banner(HDC dc, const UiFonts *f, const RECT *r, const char *text, int selected, int hover,
                      RECT *button)
{
    RECT t = *r, b;
    int bw = ui_px(f, 110);
    ui_chamfer(dc, r, ui_px(f, 8), RGB(58, 34, 6), C_ORANGE);
    SetRect(&b, r->right - bw - ui_px(f, 5), r->top + ui_px(f, 5), r->right - ui_px(f, 5), r->bottom - ui_px(f, 5));
    ui_chamfer(dc, &b, ui_px(f, 6), selected || hover ? C_ORANGE : RGB(150, 84, 10),
               selected ? C_WHITE : C_ORANGE);
    ui_text(dc, f->head, selected || hover ? RGB(30, 16, 0) : C_WHITE, &b, "UPDATE",
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    t.left += ui_px(f, 14);
    t.right = b.left - ui_px(f, 8);
    ui_text(dc, f->body, RGB(255, 214, 150), &t, text, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (button) *button = b;
}

/* ---- the controls page ---------------------------------------------------- */

int ui_controls_rows(void) { return kb_action_count + UI_MOUSE_ROWS; }

static void key_slot(HDC dc, const UiFonts *f, const RECT *r, const char *name, int sel, int listen, int hover)
{
    char show[32];
    COLORREF fill = listen ? C_LISTEN : (sel ? C_LIT : (hover ? RGB(10, 38, 80) : C_PANEL));
    COLORREF edge = listen ? C_ORANGE : (sel ? C_LIT_EDGE : (hover ? C_CYAN : C_EDGE));
    ui_chamfer(dc, r, ui_px(f, 5), fill, edge);
    if (listen) {
        ui_text(dc, f->fine, C_ORANGE, r, "Press a key", DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    if (!name) {
        ui_text(dc, f->fine, C_DIM, r, "-", DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    kb_display(name, show, sizeof show);
    ui_text(dc, f->key, C_WHITE, r, show, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void action_label(HDC dc, const UiFonts *f, const RECT *r, const KbAction *a, int sel)
{
    RECT t = *r;
    int w;
    t.left += ui_px(f, 12);
    ui_text(dc, f->body, a->tone == 1 ? C_YELLOW : (sel ? C_WHITE : C_TEXT), &t, a->label,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (!a->dual) return;
    w = text_w(dc, f->body, a->label);
    t.left += w + ui_px(f, 8);
    ui_text(dc, f->fine, C_ORANGE, &t, a->dual, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

/* a section of the settings rows from..to, from y down; returns the y after it */
static int option_rows(HDC dc, const UiFonts *f, const UiControls *c, const char *title, int from, int to, int x0, int x1,
                       int y, int rh, UiHit *hits, int max, int *nh)
{
    RECT hr;
    int i;
    SetRect(&hr, x0, y, x1, y + rh);
    ui_section(dc, f, &hr, title);
    y += rh;
    for (i = from; i < to; i++) {
        RECT row, l, r;
        int id = kb_action_count + i;
        SetRect(&row, x0, y, x1, y + rh - ui_px(f, 3));
        ui_setting_row(dc, f, &row, c->opt_label[i] ? c->opt_label[i] : "", c->opt_val[i] ? c->opt_val[i] : "",
                       c->sel_row == id, c->hover_row == id, c->opt_flags[i], &l, &r);
        if (hits && *nh + 1 < max) {
            hits[*nh].row = id; hits[*nh].col = UI_HIT_PREV; hits[*nh].r = l; ++*nh;
            hits[*nh].row = id; hits[*nh].col = UI_HIT_NEXT; hits[*nh].r = r; ++*nh;
        }
        y += rh;
    }
    return y;
}

int ui_controls(HDC dc, const UiFonts *f, const RECT *area, const UiControls *c, UiHit *hits, int max)
{
    /* Left column: Movement, Look, Combat, Controller. Right column: Actions, Menus, Mouse. */
    int split = 17, nh = 0, col, gap = ui_px(f, 28);
    int cw = (area->right - area->left - gap) / 2;
    int rows_l = split + 4 + UI_MOUSE_ROWS - UI_MOUSE_SECTION;
    int rows_r = (kb_action_count - split) + UI_MOUSE_SECTION + 3 + (c->button ? 1 : 0);
    int units = rows_l > rows_r ? rows_l : rows_r;
    int rh = (area->bottom - area->top) / units;
    if (rh > ui_px(f, 30)) rh = ui_px(f, 30);

    for (col = 0; col < 2; col++) {
        int x0 = area->left + col * (cw + gap), x1 = x0 + cw, y = area->top;
        int first = col ? split : 0, last = col ? kb_action_count : split, i;
        int labw = cw * 44 / 100, sw = (cw - labw - ui_px(f, 4) * KB_SLOTS) / KB_SLOTS;
        for (i = first; i < last; i++) {
            const KbAction *a = &kb_actions[i];
            RECT row;
            int s, sel = c->sel_row == i;
            if (a->section) {
                RECT hr;
                SetRect(&hr, x0, y, x1, y + rh);
                ui_section(dc, f, &hr, a->section);
                y += rh;
            }
            SetRect(&row, x0, y, x1, y + rh - ui_px(f, 3));
            if (sel || c->hover_row == i)
                ui_chamfer(dc, &row, ui_px(f, 6), sel ? RGB(10, 40, 84) : RGB(8, 32, 68),
                           sel ? C_EDGE : RGB(8, 32, 68));
            {
                RECT lr = row;
                lr.right = x0 + labw;
                action_label(dc, f, &lr, a, sel);
            }
            for (s = 0; s < KB_SLOTS; s++) {
                RECT sr;
                int sx = x0 + labw + s * (sw + ui_px(f, 4));
                SetRect(&sr, sx, row.top + ui_px(f, 2), sx + sw, row.bottom - ui_px(f, 2));
                key_slot(dc, f, &sr, kb_slot(c->map, i, s), sel && c->sel_col == s,
                         sel && c->sel_col == s && c->listening, c->hover_row == i && c->hover_col == s);
                if (hits && nh < max) { hits[nh].row = i; hits[nh].col = s; hits[nh].r = sr; nh++; }
            }
            y += rh;
        }
        if (col == 0)
            option_rows(dc, f, c, "Controller", UI_MOUSE_SECTION, UI_MOUSE_ROWS, x0, x1, y, rh, hits, max, &nh);
        else {
            y = option_rows(dc, f, c, "Mouse", 0, UI_MOUSE_SECTION, x0, x1, y, rh, hits, max, &nh);
            if (c->button) {
                RECT b;
                int id = kb_action_count + UI_MOUSE_ROWS;
                SetRect(&b, x0 + labw, y + ui_px(f, 2), x1, y + rh - ui_px(f, 3));
                ui_button(dc, f, &b, c->button, c->sel_row == id, c->hover_row == id);
                if (hits && nh < max) { hits[nh].row = id; hits[nh].col = UI_HIT_BUTTON; hits[nh].r = b; nh++; }
            }
        }
    }
    return nh;
}

/* ---- the settings pages' art ----------------------------------------------------------------------------------------
 * Line icons on a 16 x 16 grid, drawn with round pens: small in the tabs, large with a glow in the art panel. */
static HPEN round_pen(int width, COLORREF c)
{
    LOGBRUSH lb;
    lb.lbStyle = BS_SOLID; lb.lbColor = c; lb.lbHatch = 0;
    return ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, width < 1 ? 1 : width, &lb, 0, NULL);
}

static void icon_shape(HDC dc, int icon, int cx, int cy, int size)
{
#define IX(u) (cx + (int)(((u) - 8.0f) * size / 16.0f))
#define IY(u) (cy + (int)(((u) - 8.0f) * size / 16.0f))
#define LN(a, b, c, d) (MoveToEx(dc, IX(a), IY(b), NULL), LineTo(dc, IX(c), IY(d)))
    switch (icon) {
    case UI_ICON_DISPLAY:
        Rectangle(dc, IX(1), IY(2), IX(15), IY(12));
        LN(3, 10, 6, 7); LN(6, 7, 8, 9); LN(8, 9, 11, 5); LN(11, 5, 13, 7);
        LN(8, 12, 8, 14.5f); LN(4.5f, 14.5f, 11.5f, 14.5f);
        break;
    case UI_ICON_GRAPHICS: {        /* a gem: facets catching light */
        POINT p[6];
        p[0].x = IX(4); p[0].y = IY(2.5f); p[1].x = IX(12); p[1].y = IY(2.5f); p[2].x = IX(15); p[2].y = IY(6);
        p[3].x = IX(8); p[3].y = IY(14.5f); p[4].x = IX(1); p[4].y = IY(6); p[5] = p[0];
        Polyline(dc, p, 6);
        LN(1, 6, 15, 6); LN(4, 2.5f, 6, 6); LN(12, 2.5f, 10, 6); LN(6, 6, 8, 14.5f); LN(10, 6, 8, 14.5f);
        LN(8, 2.5f, 6, 6); LN(8, 2.5f, 10, 6);
        break;
    }
    case UI_ICON_GAMEPLAY:
        Ellipse(dc, IX(2.5f), IY(2.5f), IX(13.5f), IY(13.5f));
        LN(8, 0.5f, 8, 5); LN(8, 11, 8, 15.5f); LN(0.5f, 8, 5, 8); LN(11, 8, 15.5f, 8);
        Ellipse(dc, IX(7.3f), IY(7.3f), IX(8.7f), IY(8.7f));
        break;
    case UI_ICON_NETWORK:
        Ellipse(dc, IX(6), IY(1), IX(10), IY(5));
        Ellipse(dc, IX(1), IY(11), IX(5), IY(15));
        Ellipse(dc, IX(11), IY(11), IX(15), IY(15));
        LN(7, 5, 4, 11); LN(9, 5, 12, 11); LN(5, 13, 11, 13);
        break;
    case UI_ICON_CONTROLS: {
        POINT p[11];
        static const float g[11][2] = { {4, 4}, {12, 4}, {14.5f, 9}, {15, 12.5f}, {13, 13.5f}, {10.5f, 10.5f},
                                        {5.5f, 10.5f}, {3, 13.5f}, {1, 12.5f}, {1.5f, 9}, {4, 4} };
        int i;
        for (i = 0; i < 11; i++) { p[i].x = IX(g[i][0]); p[i].y = IY(g[i][1]); }
        Polyline(dc, p, 11);
        LN(3.5f, 7.5f, 6.5f, 7.5f); LN(5, 6, 5, 9);
        Ellipse(dc, IX(10.3f), IY(5.8f), IX(11.7f), IY(7.2f));
        Ellipse(dc, IX(11.8f), IY(7.3f), IX(13.2f), IY(8.7f));
        break;
    }
    case UI_ICON_LIVE:              /* a globe: online */
        Ellipse(dc, IX(1), IY(1), IX(15), IY(15));
        Ellipse(dc, IX(5), IY(1), IX(11), IY(15));
        LN(1, 8, 15, 8);
        Arc(dc, IX(2), IY(-2), IX(14), IY(6.5f), IX(1), IY(4.5f), IX(15), IY(4.5f));
        Arc(dc, IX(2), IY(9.5f), IX(14), IY(18), IX(15), IY(11.5f), IX(1), IY(11.5f));
        break;
    case UI_ICON_AUDIO: {           /* a speaker and two sound waves */
        POINT p[7];
        static const float g[7][2] = { {1, 6}, {4, 6}, {8, 2.5f}, {8, 13.5f}, {4, 10}, {1, 10}, {1, 6} };
        int i;
        for (i = 0; i < 7; i++) { p[i].x = IX(g[i][0]); p[i].y = IY(g[i][1]); }
        Polyline(dc, p, 7);
        Arc(dc, IX(6.5f), IY(5), IX(12), IY(11), IX(10), IY(12), IX(10), IY(4));
        Arc(dc, IX(6), IY(2), IX(15), IY(14), IX(11.5f), IY(15), IX(11.5f), IY(1));
        break;
    }
    case UI_ICON_EXTRAS:
        Ellipse(dc, IX(1), IY(1), IX(15), IY(15));
        Ellipse(dc, IX(6.5f), IY(6.5f), IX(9.5f), IY(9.5f));
        Arc(dc, IX(3.5f), IY(3.5f), IX(12.5f), IY(12.5f), IX(12), IY(2), IX(2), IY(7));
        break;
    }
#undef LN
#undef IX
#undef IY
}

void ui_icon(HDC dc, int icon, int cx, int cy, int size, int width, COLORREF c)
{
    HPEN pen = round_pen(width, c);
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    icon_shape(dc, icon, cx, cy, size);
    SelectObject(dc, op); SelectObject(dc, ob);
    DeleteObject(pen);
}

void ui_tabs(HDC dc, const UiFonts *f, const RECT *strip, const char *const *tabs, const int *icons, int n,
             int active, int focused, int hover, RECT *rects)
{
    int i, gap = ui_px(f, 6), w, x = strip->left, is = ui_px(f, 18);
    if (n <= 0) return;
    w = (strip->right - strip->left - gap * (n - 1)) / n;
    if (icons)                              /* a name that doesn't fit beside its icon: no icons on any tab */
        for (i = 0; i < n; i++)
            if (is + ui_px(f, 8) + text_w(dc, f->head, tabs[i]) > w - ui_px(f, 12)) { icons = NULL; break; }
    hline(dc, strip->left, strip->right, strip->bottom + ui_px(f, 3), C_EDGE, 1);
    for (i = 0; i < n; i++, x += w + gap) {
        RECT tr, t;
        COLORREF c = i == active ? C_WHITE : (i == hover ? C_CYAN : C_DIM);
        int tw = text_w(dc, f->head, tabs[i]), total = is + ui_px(f, 8) + tw, x0;
        SetRect(&tr, x, strip->top, x + w, strip->bottom);
        if (i == active)
            ui_chamfer(dc, &tr, ui_px(f, 8), C_LIT, focused ? C_LIT_EDGE : C_BAND_EDGE);
        else
            ui_chamfer(dc, &tr, ui_px(f, 8), RGB(8, 30, 64), i == hover ? C_CYAN : RGB(24, 62, 110));
        if (i == active) {                  /* a lit bar along the bottom */
            RECT bar;
            HBRUSH b = CreateSolidBrush(C_CYAN);
            SetRect(&bar, tr.left + ui_px(f, 14), tr.bottom - ui_px(f, 4), tr.right - ui_px(f, 14), tr.bottom - ui_px(f, 2));
            FillRect(dc, &bar, b);
            DeleteObject(b);
        }
        x0 = tr.left + (w - total) / 2;
        if (x0 < tr.left + ui_px(f, 8)) x0 = tr.left + ui_px(f, 8);
        if (!icons) {                       /* the name alone, centred */
            x0 = tr.left + (w - tw) / 2 - is - ui_px(f, 8);
            if (x0 + is + ui_px(f, 8) < tr.left + ui_px(f, 4)) x0 = tr.left + ui_px(f, 4) - is - ui_px(f, 8);
        } else
            ui_icon(dc, icons[i], x0 + is / 2, (tr.top + tr.bottom) / 2, is, ui_px(f, 2), c);
        SetRect(&t, x0 + is + ui_px(f, 8), tr.top, tr.right - ui_px(f, 4), tr.bottom);
        ui_text(dc, f->head, c, &t, tabs[i], DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (rects) rects[i] = tr;
    }
}

void ui_art_panel(HDC dc, const UiFonts *f, const RECT *r, int icon, const char *title)
{
    int w = r->right - r->left, h = r->bottom - r->top, cx = (r->left + r->right) / 2, cy, R, i;
    HPEN pen;
    HGDIOBJ op, ob;
    RECT t;
    static const COLORREF glow[3] = { RGB(12, 40, 80), RGB(26, 78, 140), C_CYAN };
    ui_chamfer(dc, r, ui_px(f, 22), RGB(5, 20, 46), C_EDGE);
    R = (w < h * 3 / 4 ? w : h * 3 / 4) / 2 - ui_px(f, 26);
    if (R < ui_px(f, 30)) R = ui_px(f, 30);
    cy = r->top + ui_px(f, 26) + R + ui_px(f, 12);
    /* rings and ticks, like a Forerunner dial */
    ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    pen = CreatePen(PS_SOLID, 1, RGB(26, 70, 126));
    op = SelectObject(dc, pen);
    Ellipse(dc, cx - R - ui_px(f, 10), cy - R - ui_px(f, 10), cx + R + ui_px(f, 10), cy + R + ui_px(f, 10));
    Ellipse(dc, cx - R * 3 / 5, cy - R * 3 / 5, cx + R * 3 / 5, cy + R * 3 / 5);
    for (i = 0; i < 24; i++) {
        double a = i * 3.14159265 / 12;
        int r0 = R + ui_px(f, 10), r1 = R + ui_px(f, i % 6 == 0 ? 20 : 15);
        MoveToEx(dc, cx + (int)(cos(a) * r0), cy + (int)(sin(a) * r0), NULL);
        LineTo(dc, cx + (int)(cos(a) * r1), cy + (int)(sin(a) * r1));
    }
    SelectObject(dc, op);
    DeleteObject(pen);
    pen = CreatePen(PS_SOLID, ui_px(f, 3) > 1 ? ui_px(f, 3) : 2, RGB(36, 100, 170));
    op = SelectObject(dc, pen);
    Arc(dc, cx - R, cy - R, cx + R, cy + R, cx + R, cy - R / 3, cx + R / 3, cy - R);           /* two lit arcs */
    Arc(dc, cx - R, cy - R, cx + R, cy + R, cx - R, cy + R / 3, cx - R / 3, cy + R);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pen);
    for (i = 0; i < 3; i++)                 /* the icon with a glow */
        ui_icon(dc, icon, cx, cy, R * 9 / 10, ui_px(f, 12 - 4 * i), glow[i]);
    ui_icon(dc, icon, cx, cy, R * 9 / 10, ui_px(f, 1), C_WHITE);
    if (title) {
        SetRect(&t, r->left, cy + R + ui_px(f, 26), r->right, cy + R + ui_px(f, 56));
        ui_text(dc, f->title, C_WHITE, &t, title, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

void ui_help_box(HDC dc, const UiFonts *f, const RECT *r, const char *title, const char *text, const char *why_off,
                 int next_start)
{
    RECT t, bar;
    HBRUSH b;
    int pad = ui_px(f, 18);
    ui_chamfer(dc, r, ui_px(f, 12), RGB(5, 20, 46), C_EDGE);
    SetRect(&bar, r->left + ui_px(f, 8), r->top + ui_px(f, 14), r->left + ui_px(f, 11), r->bottom - ui_px(f, 14));
    b = CreateSolidBrush(why_off ? C_ORANGE : C_CYAN);
    FillRect(dc, &bar, b);
    DeleteObject(b);
    if (!title) return;
    SetRect(&t, r->left + pad, r->top + ui_px(f, 10), r->right - pad, r->top + ui_px(f, 38));
    ui_text(dc, f->head, C_CYAN, &t, title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SetRect(&t, r->left + pad, r->top + ui_px(f, 42), r->right - pad, r->bottom - ui_px(f, 34));
    ui_text(dc, f->body, C_TEXT, &t, text ? text : "", DT_LEFT | DT_TOP | DT_WORDBREAK);
    SetRect(&t, r->left + pad, r->bottom - ui_px(f, 32), r->right - pad, r->bottom - ui_px(f, 8));
    if (why_off) {
        ui_text(dc, f->body, C_ORANGE, &t, why_off, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else if (next_start) {
        ui_next_start_mark(dc, f, t.left + ui_px(f, 7), (t.top + t.bottom) / 2, C_YELLOW);
        t.left += ui_px(f, 22);
        ui_text(dc, f->body, C_YELLOW, &t, "Takes effect at the next start.", DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
}

void ui_progress(HDC dc, const UiFonts *f, const RECT *r, int permille, const char *text, COLORREF text_c)
{
    RECT fill = *r, t = *r;
    ui_chamfer(dc, r, ui_px(f, 6), RGB(5, 18, 40), C_EDGE);
    if (permille > 0) {
        HBRUSH b = CreateSolidBrush(RGB(30, 96, 168));
        InflateRect(&fill, -ui_px(f, 3), -ui_px(f, 3));
        fill.right = fill.left + (int)((long long)(fill.right - fill.left) * (permille > 1000 ? 1000 : permille) / 1000);
        if (fill.right > fill.left) FillRect(dc, &fill, b);
        DeleteObject(b);
    }
    InflateRect(&t, -ui_px(f, 10), 0);
    ui_text(dc, f->fine, text_c ? text_c : C_WHITE, &t, text ? text : "", DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

int ui_job_panel(HDC dc, const UiFonts *f, const RECT *r, const char *title, const char *text, const char *button,
                 int button_sel, int button_hover, RECT *button_r, int permille, const char *status, int failed)
{
    RECT t, row;
    int pad = ui_px(f, 16), bw = ui_px(f, 230);
    ui_chamfer(dc, r, ui_px(f, 12), RGB(5, 20, 46), C_EDGE);
    SetRect(&t, r->left + pad, r->top + ui_px(f, 8), r->right - pad, r->top + ui_px(f, 34));
    ui_text(dc, f->head, C_CYAN, &t, title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SetRect(&t, r->left + pad, r->top + ui_px(f, 36), r->right - pad, r->bottom - ui_px(f, 54));
    ui_text(dc, f->fine, C_TEXT, &t, text ? text : "", DT_LEFT | DT_TOP | DT_WORDBREAK);
    SetRect(&row, r->left + pad, r->bottom - ui_px(f, 48), r->right - pad, r->bottom - ui_px(f, 12));
    if (button_r) SetRectEmpty(button_r);
    if (button) {
        RECT b = row;
        b.left = b.right - bw;
        ui_button(dc, f, &b, button, button_sel, button_hover);
        if (button_r) *button_r = b;
        row.right = b.left - ui_px(f, 12);
    }
    if (status && status[0])
        ui_progress(dc, f, &row, permille, status, failed ? C_ORANGE : 0);
    return 1;
}

void ui_checkbox(HDC dc, const UiFonts *f, const RECT *r, const char *label, int checked, int hover)
{
    int s = ui_px(f, 18), cy = (r->top + r->bottom) / 2;
    RECT b, t;
    SetRect(&b, r->left, cy - s / 2, r->left + s, cy + s / 2);
    ui_chamfer(dc, &b, ui_px(f, 3), checked ? C_LIT : C_PANEL, hover ? C_CYAN : (checked ? C_LIT_EDGE : C_EDGE));
    if (checked) {                          /* a tick */
        HPEN pen = CreatePen(PS_SOLID, ui_px(f, 2) > 1 ? ui_px(f, 2) : 2, C_WHITE);
        HGDIOBJ op = SelectObject(dc, pen);
        MoveToEx(dc, b.left + s * 4 / 18, cy, NULL);
        LineTo(dc, b.left + s * 8 / 18, b.top + s * 13 / 18);
        LineTo(dc, b.left + s * 14 / 18, b.top + s * 5 / 18);
        SelectObject(dc, op);
        DeleteObject(pen);
    }
    SetRect(&t, b.right + ui_px(f, 10), r->top, r->right, r->bottom);
    ui_text(dc, f->body, hover ? C_WHITE : C_TEXT, &t, label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

void ui_field(HDC dc, const UiFonts *f, const RECT *r, const char *text, int placeholder, int hover)
{
    RECT t = *r;
    ui_chamfer(dc, r, ui_px(f, 6), RGB(4, 16, 36), hover ? C_CYAN : C_EDGE);
    InflateRect(&t, -ui_px(f, 12), 0);
    ui_text(dc, f->body, placeholder ? C_DIM : C_WHITE, &t, text, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
}
