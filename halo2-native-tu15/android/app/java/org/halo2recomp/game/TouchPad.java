package org.halo2recomp.game;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.view.MotionEvent;
import android.view.View;
import java.util.ArrayList;

/* The on-screen touch controls (the user, 2026-12-15), drawn over the game; app_touch.c turns them into player 1's
 * pad. Two layouts: playing (a player in control): a floating move stick on the left, the rest of the right side
 * turns the view by dragging (as a mouse would, not a stick), Fire under the right thumb (dragging on it aims too;
 * issue #54), Jump, Melee, Reload, Switch, Grenade, Zoom in a tight arc around it, Crouch by the stick,
 * grenade swap, flashlight, Pause and Score along the top; menus and cutscenes: a D-pad, A, B, X, Y,
 * Start and Back. In both a gear beside Start opens the settings menu, as Android's own Back does. Face buttons show their Xbox letter so the game's "Press X" prompts match.
 * Settings (the settings menu, app_menu.c): Touch controls on/off, opacity, size, look speed, and double tap to fire
 * (off by default: a double tap on the aiming side = one shot, held = the trigger held, still aiming). While they are on, a
 * controller in use puts them away (nothing drawn, the pad's input alone) until the screen is touched again.
 * Both layouts are the player's to change (Edit touch controls, TouchEditor): each control's place and size, which ones
 * are there, also twice; kept in <install>/touch_layout.txt. */
final class TouchPad extends View {
    static native void nativeTouchPad(int buttons, int analog, int lx, int ly, boolean on);
    static native void nativeTouchLook(float dx, float dy);
    static native int nativeTouchInPlay();
    static native int nativeBtnStyle();     /* app_touch.c: the game's button prompt style (h2_buttons.c) */

    /* the pad's wButtons */
    private static final int DPAD_UP = 0x1, DPAD_DOWN = 0x2, DPAD_LEFT = 0x4, DPAD_RIGHT = 0x8, START = 0x10,
            BACK = 0x20, LTHUMB = 0x40, RTHUMB = 0x80;
    /* analog buttons: bit n = XBOX_BUTTON_* n */
    private static final int A = 1, B = 2, X = 4, Y = 8, BLACK = 16, WHITE = 32, LT = 64, RT = 128;

    /* a control: its place in dp (from the right or left edge or the middle, from the bottom or top), radius in dp */
    private static final class Btn {
        final String key, letter, label;
        float ax, ay, r;
        boolean fromRight, fromTop, center;
        final boolean look;             /* dragging on it aims (Fire) */
        final int wbit, abit;
        float cx, cy, pr;               /* px, set by layout() */
        int held;                       /* fingers on it */
        Btn(String key, String letter, String label, int wbit, int abit, boolean look) {
            this.key = key; this.letter = letter; this.label = label; this.wbit = wbit; this.abit = abit; this.look = look;
        }
        boolean stick() { return key.equals("STICK"); }
    }

    private static final String GEAR = "GEAR";      /* the settings menu */

    /* what a control can be, in the Add list's order; the move stick is for playing only */
    private static final String[] KEYS = { "RT", "A", "B", "X", "Y", "LT", "RS", "LS", "BLACK", "WHITE", "START", "BACK", GEAR,
            "UP", "DOWN", "LEFT", "RIGHT", "STICK" };

    private static Btn make(String key, boolean play) {
        switch (key) {
        case "A": return new Btn(key, "A", play ? "JUMP" : "", 0, A, false);
        case "B": return new Btn(key, "B", play ? "MELEE" : "", 0, B, false);
        case "X": return new Btn(key, "X", play ? "RELOAD" : "", 0, X, false);
        case "Y": return new Btn(key, "Y", play ? "SWITCH" : "", 0, Y, false);
        case "LT": return new Btn(key, "LT", play ? "GRENADE" : "", 0, LT, false);
        case "RT": return new Btn(key, "RT", play ? "FIRE" : "", 0, RT, play);
        case "LS": return new Btn(key, "LS", play ? "CROUCH" : "", LTHUMB, 0, false);
        case "RS": return new Btn(key, "RS", play ? "ZOOM" : "", RTHUMB, 0, false);
        case "BLACK": return new Btn(key, "", play ? "SWAP" : "BLACK", 0, BLACK, false);
        case "WHITE": return new Btn(key, "", play ? "LIGHT" : "WHITE", 0, WHITE, false);
        case "START": return new Btn(key, "", play ? "PAUSE" : "START", START, 0, false);
        case "BACK": return new Btn(key, "", play ? "SCORE" : "BACK", BACK, 0, false);
        case "UP": return new Btn(key, "\u25B2", "", DPAD_UP, 0, false);
        case "DOWN": return new Btn(key, "\u25BC", "", DPAD_DOWN, 0, false);
        case "LEFT": return new Btn(key, "\u25C0", "", DPAD_LEFT, 0, false);
        case "RIGHT": return new Btn(key, "\u25B6", "", DPAD_RIGHT, 0, false);
        case GEAR: return new Btn(key, "", "", 0, 0, false);
        case "STICK": return play ? new Btn(key, "", "", 0, 0, false) : null;
        default: return null;
        }
    }

    /* the editor (TouchEditor); fields first: the constructor reads the layout */
    static final int SIZE_MIN = 50, SIZE_MAX = 250;
    private static final int MOST = 40;         /* controls in a layout */
    private boolean mEdit, mLayoutLoaded;
    private Btn mSel;
    private Runnable mSelChanged;
    private int mDragId = -1;
    private float mDragDx, mDragDy, mPinch, mPinchR, mMovedPx, mDownX, mDownY;

    private final ArrayList<Btn> mPlay = new ArrayList<>(), mMenu = new ArrayList<>();
    private ArrayList<Btn> mBtns;
    private final Paint mFill = new Paint(Paint.ANTI_ALIAS_FLAG), mEdge = new Paint(Paint.ANTI_ALIAS_FLAG),
            mText = new Paint(Paint.ANTI_ALIAS_FLAG), mSmall = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final float mDensity;
    private boolean mEnabled = true, mAway, mInPlay, mLaidOut, mDoubleTap;
    private int mAlpha = 50, mSize = 100, mLook = 100;
    private int mStyle;                 /* the prompts' style: the buttons show the same letters (face()) */
    private int mW, mH;
    private int mIl, mIt, mIr, mIb;     /* the safe area's insets (camera cut-out, system bars), px */

    /* fingers: what each one holds (a button, the stick or looking) */
    private static final int F_NONE = 0, F_BTN = 1, F_STICK = 2, F_LOOK = 3;
    private final int[] mKind = new int[10];
    private final Btn[] mOn = new Btn[10];
    private final float[] mLastX = new float[10], mLastY = new float[10];
    private int mStickId = -1;
    private float mStickX, mStickY, mKnobX, mKnobY, mStickR;
    private int mLx, mLy;
    /* double-tap fire on the aiming side (a setting) */
    private static final long TAP_MS = 250, DOUBLE_MS = 320, SHOT_MS = 120;
    private final boolean[] mFire = new boolean[10];
    private final long[] mDownAt = new long[10];
    private final float[] mMoved = new float[10];
    private int mFireHeld;
    private long mFireUntil, mTapUpAt;
    private float mTapX, mTapY;

    TouchPad(Context c) {
        super(c);
        mDensity = c.getResources().getDisplayMetrics().density;
        mEdge.setStyle(Paint.Style.STROKE);
        mText.setTypeface(Typeface.DEFAULT_BOLD);
        mText.setTextAlign(Paint.Align.CENTER);
        mSmall.setTypeface(Typeface.DEFAULT_BOLD);
        mSmall.setTextAlign(Paint.Align.CENTER);
        defaults(mPlay, true);
        defaults(mMenu, false);
        mBtns = mMenu;
        setWillNotDraw(false);
        tick();
    }

    private static void put(ArrayList<Btn> list, boolean play, String key, float ax, float ay, float r, boolean fromRight,
                            boolean fromTop, boolean center) {
        Btn b = make(key, play);
        if (b == null) return;
        b.ax = ax; b.ay = ay; b.r = r; b.fromRight = fromRight; b.fromTop = fromTop; b.center = center;
        list.add(b);
    }

    private static void defaults(ArrayList<Btn> l, boolean play) {
        l.clear();
        if (play) {
            /* Fire where the right thumb rests, the biggest, and it aims as well; the others in a tight arc around it at
             * the bottom right corner (Jump in the corner), leaving the middle of the right side free for aiming; left
             * side the stick and Crouch; top row the small ones (Swap and Light left of the weapon and ammo display in
             * the top right corner) */
            put(l, true, "STICK", 130, 140, 58, false, false, false);
            put(l, true, "RT", 132, 134, 40, true, false, false);
            put(l, true, "A", 50, 60, 32, true, false, false);
            put(l, true, "X", 140, 48, 28, true, false, false);
            put(l, true, "B", 48, 150, 28, true, false, false);
            put(l, true, "LT", 128, 222, 28, true, false, false);
            put(l, true, "Y", 48, 234, 26, true, false, false);
            put(l, true, "RS", 222, 44, 24, true, false, false);
            put(l, true, "LS", 250, 56, 28, false, false, false);
            put(l, true, "BLACK", 220, 34, 24, true, true, false);
            put(l, true, "WHITE", 160, 34, 24, true, true, false);
            put(l, true, "START", 36, 30, 20, false, true, true);
            put(l, true, "BACK", -36, 30, 20, false, true, true);
            put(l, true, GEAR, 108, 30, 20, false, true, true);
        } else {
            /* a D-pad on the left, A B X Y on the right */
            put(l, false, "UP", 130, 204, 30, false, false, false);
            put(l, false, "DOWN", 130, 76, 30, false, false, false);
            put(l, false, "LEFT", 66, 140, 30, false, false, false);
            put(l, false, "RIGHT", 194, 140, 30, false, false, false);
            put(l, false, "A", 118, 76, 32, true, false, false);
            put(l, false, "B", 54, 140, 32, true, false, false);
            put(l, false, "X", 182, 140, 32, true, false, false);
            put(l, false, "Y", 118, 204, 32, true, false, false);
            put(l, false, "START", 36, 30, 20, false, true, true);
            put(l, false, "BACK", -36, 30, 20, false, true, true);
            put(l, false, GEAR, 108, 30, 20, false, true, true);
        }
    }

    /* a control's own size (dp) in a layout: 100 % in the editor; one the layout does not have is 28 */
    private static float baseSize(String key, boolean play) {
        ArrayList<Btn> l = new ArrayList<>();
        defaults(l, play);
        for (Btn b : l) if (b.key.equals(key)) return b.r;
        return 28;
    }

    /* ---- the player's layout: "[play]" and "[menu]", then a line a control:
     * key, left|right|middle, bottom|top, how far from there (dp), radius (dp). A layout not in the file, or a file that
     * cannot be read, is the app's own. "[gear]" first: saved since there is a gear; without it one is put in. ---- */
    String layoutText() {
        StringBuilder t = new StringBuilder("[gear]\n");
        for (int k = 0; k < 2; k++) {
            t.append(k == 0 ? "[play]\n" : "[menu]\n");
            for (Btn b : k == 0 ? mPlay : mMenu)
                t.append(String.format(java.util.Locale.ROOT, "%s %s %s %.1f %.1f %.1f\n", b.key,
                        b.center ? "middle" : b.fromRight ? "right" : "left", b.fromTop ? "top" : "bottom", b.ax, b.ay, b.r));
        }
        return t.toString();
    }

    void layoutRead(String text) {
        ArrayList<Btn> play = null, menu = null, cur = null;
        for (String line : text.split("\n")) {
            line = line.trim();
            if (line.equals("[play]")) { cur = play = new ArrayList<>(); continue; }
            if (line.equals("[menu]")) { cur = menu = new ArrayList<>(); continue; }
            String[] f = line.split("\\s+");
            if (cur == null || f.length != 6 || cur.size() >= MOST) continue;
            try {
                float ax = Float.parseFloat(f[3]), ay = Float.parseFloat(f[4]), r = Float.parseFloat(f[5]);
                if (!(Math.abs(ax) < 5000) || !(Math.abs(ay) < 5000) || !(r > 0)) continue;     /* NaN too */
                put(cur, cur == play, f[0], ax, ay, Math.max(8, Math.min(r, 200)), f[1].equals("right"), f[2].equals("top"),
                    f[1].equals("middle"));
            } catch (NumberFormatException e) { }
        }
        if (!text.contains("[gear]")) {
            if (play != null) put(play, true, GEAR, 108, 30, 20, false, true, true);
            if (menu != null) put(menu, false, GEAR, 108, 30, 20, false, true, true);
        }
        releaseAll();
        if (play != null) { mPlay.clear(); mPlay.addAll(play); } else defaults(mPlay, true);
        if (menu != null) { mMenu.clear(); mMenu.addAll(menu); } else defaults(mMenu, false);
        if (mW > 0) layout();
        invalidate();
    }

    private static java.io.File layoutFile() {
        String d = "";
        try { d = MainActivity.nativeInstallDir(); } catch (Throwable t) { }
        return d == null || d.isEmpty() ? null : new java.io.File(d, "touch_layout.txt");
    }

    /* the folder is known once the native side has started: tried from tick() till then */
    private void layoutLoad() {
        java.io.File f = layoutFile();
        if (f == null) return;
        mLayoutLoaded = true;
        if (!f.exists() || f.length() > 65536) return;
        try { layoutRead(new String(java.nio.file.Files.readAllBytes(f.toPath()), java.nio.charset.StandardCharsets.UTF_8)); }
        catch (java.io.IOException e) { android.util.Log.w("halo2", "touch_layout.txt: " + e); }
    }

    void layoutSave() {
        java.io.File f = layoutFile();
        if (f == null) return;
        java.io.File part = new java.io.File(f.getPath() + ".part");
        try {
            java.nio.file.Files.write(part.toPath(), layoutText().getBytes(java.nio.charset.StandardCharsets.UTF_8));
            if (!part.renameTo(f)) throw new java.io.IOException("rename");
        } catch (java.io.IOException e) {
            part.delete();
            android.widget.Toast.makeText(getContext(), MainActivity.tr("The layout could not be saved."),
                    android.widget.Toast.LENGTH_LONG).show();
        }
    }

    /* ---- the editor's side (TouchEditor): one layout shown whole, the finger moves what it touches ---- */
    void editStart(Runnable selChanged) {
        releaseAll();
        mEdit = true; mSel = null; mDragId = -1; mSelChanged = selChanged;
        send();                                 /* nothing held while editing */
        invalidate();
    }
    void editEnd() {
        mEdit = false; mSel = null; mSelChanged = null;
        mBtns = mInPlay ? mPlay : mMenu;
        invalidate();
    }
    void editShow(boolean play) { mBtns = play ? mPlay : mMenu; mSel = null; mDragId = -1; invalidate(); }
    boolean editPlaying() { return mBtns == mPlay; }
    String editName() { return mSel == null ? null : name(mSel.key); }
    int editSizeNow() { return mSel == null ? 100 : Math.round(mSel.r * 100 / baseSize(mSel.key, editPlaying())); }

    void editSize(int percent) {
        if (mSel == null) return;
        mSel.r = baseSize(mSel.key, editPlaying()) * Math.max(SIZE_MIN, Math.min(percent, SIZE_MAX)) / 100f;
        place(mSel, mSel.cx, mSel.cy);
    }

    void editRemove() {
        if (mSel != null) mBtns.remove(mSel);
        mSel = null;
        invalidate();
    }

    void editReset() { defaults(mBtns, editPlaying()); mSel = null; layout(); invalidate(); }

    /* what can be added: everything, also a second one of what is there (Fire on both sides), but one stick */
    String[] editKeys() {
        ArrayList<String> k = new ArrayList<>();
        for (String key : KEYS)
            if (make(key, editPlaying()) != null && !(key.equals("STICK") && stick() != null)) k.add(key);
        return k.toArray(new String[0]);
    }

    void editAdd(String key, float x, float y) {
        if (mBtns.size() >= MOST) return;
        Btn b = make(key, editPlaying());
        if (b == null) return;
        b.r = baseSize(key, editPlaying());
        for (Btn o : mBtns)                     /* not right on top of one added just before */
            if (Math.abs(o.cx - x) < 8 && Math.abs(o.cy - y) < 8) { x += 24 * mDensity; y += 24 * mDensity; }
        mBtns.add(b);
        mSel = b;
        place(b, x, y);
    }

    String name(String key) {
        String n;
        Btn b = make(key, editPlaying());
        if (b == null) return key;
        switch (key) {
        case "UP": return MainActivity.tr("D-pad up");
        case "DOWN": return MainActivity.tr("D-pad down");
        case "LEFT": return MainActivity.tr("D-pad left");
        case "RIGHT": return MainActivity.tr("D-pad right");
        case "STICK": return MainActivity.tr("Move stick");
        case GEAR: return MainActivity.tr("Settings menu");
        case "RT": n = "Fire"; break;
        case "A": n = "Jump"; break;
        case "B": n = "Melee"; break;
        case "X": n = "Reload / action"; break;
        case "Y": n = "Switch weapon"; break;
        case "LT": n = "Grenade"; break;
        case "RS": n = "Zoom"; break;
        case "LS": n = "Crouch"; break;
        case "BLACK": n = "Swap grenades"; break;
        case "WHITE": n = "Flashlight"; break;
        case "START": n = "Pause"; break;
        default: n = "Scoreboard"; break;
        }
        String f = face(key);
        boolean plain = b.letter.isEmpty() && !key.equals("START") && !key.equals("BACK");  /* Black, White: no such letter on a pad today */
        return !editPlaying() ? f : plain ? MainActivity.tr(n) : MainActivity.tr(n) + "  (" + f + ")";
    }

    /* a control's centre put at x, y: kept as a distance from the nearest edges, or from the middle of the top or bottom,
     * so it stays there on another screen size and with another Touch size */
    private void place(Btn b, float x, float y) {
        float u = u(), l = mIl, r = mW - mIr, mid = (l + r) / 2f, pr = b.r * u;
        x = r - l < 2 * pr ? mid : Math.max(l + pr, Math.min(x, r - pr));
        y = mH - mIt - mIb < 2 * pr ? mH / 2f : Math.max(mIt + pr, Math.min(y, mH - mIb - pr));
        b.center = Math.abs(x - mid) < (r - l) * 0.15f;
        b.fromRight = !b.center && x > mid;
        b.fromTop = y < mH / 2f;
        b.ax = (b.center ? x - mid : b.fromRight ? r - x : x - l) / u;
        b.ay = (b.fromTop ? y - mIt : mH - mIb - y) / u;
        layout();
        invalidate();
    }

    private boolean editTouch(MotionEvent ev) {
        int act = ev.getActionMasked(), idx;
        if (act == MotionEvent.ACTION_DOWN) {
            Btn b = hit(ev.getX(), ev.getY());
            mSel = b;
            mDragId = b != null ? ev.getPointerId(0) : -1;
            if (b != null) { mDragDx = b.cx - ev.getX(); mDragDy = b.cy - ev.getY(); }
            mPinch = 0; mMovedPx = 0; mDownX = ev.getX(); mDownY = ev.getY();
        } else if (act == MotionEvent.ACTION_POINTER_DOWN && ev.getPointerCount() == 2 && mSel != null) {
            mPinch = span(ev); mPinchR = mSel.r;            /* two fingers: the size, no more moving */
            mDragId = -1;
        } else if (act == MotionEvent.ACTION_MOVE && mSel != null) {
            if (mPinch > 0 && ev.getPointerCount() >= 2)
                editSize(Math.round(mPinchR * span(ev) / mPinch * 100 / baseSize(mSel.key, editPlaying())));
            else if (mDragId >= 0 && (idx = ev.findPointerIndex(mDragId)) >= 0) {
                mMovedPx = Math.max(mMovedPx, (float) Math.hypot(ev.getX(idx) - mDownX, ev.getY(idx) - mDownY));
                if (mMovedPx > 6 * mDensity)                /* a tap only chooses */
                    place(mSel, ev.getX(idx) + mDragDx, ev.getY(idx) + mDragDy);
            }
        } else if (act == MotionEvent.ACTION_POINTER_UP || act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
            mPinch = 0;
            mDragId = -1;
        }
        if (mSelChanged != null) mSelChanged.run();
        invalidate();
        return true;
    }

    private static float span(MotionEvent ev) {
        return Math.max(1, (float) Math.hypot(ev.getX(0) - ev.getX(1), ev.getY(0) - ev.getY(1)));
    }

    /* the move stick when the layout has one, and the side of the screen that is its own: where it rests */
    private Btn stick() {
        for (Btn b : mBtns) if (b.stick()) return b;
        return null;
    }
    private boolean stickSide(Btn st, float x) { return st.cx <= mW / 2f ? x < mW * 0.42f : x >= mW * 0.58f; }

    private float u() { return mDensity * mSize / 100f; }

    private void layout() {
        float u = u();
        for (ArrayList<Btn> list : new ArrayList[] { mPlay, mMenu })
            for (Btn b : list) {
                b.pr = b.r * u;
                b.cx = b.center ? (mIl + mW - mIr) / 2f + b.ax * u : b.fromRight ? mW - mIr - b.ax * u : mIl + b.ax * u;
                b.cy = b.fromTop ? mIt + b.ay * u : mH - mIb - b.ay * u;
                b.cx = Math.max(0, Math.min(b.cx, mW));     /* never lost off a smaller screen */
                b.cy = Math.max(0, Math.min(b.cy, mH));
                if (b.stick()) mStickR = b.pr;
            }
        mLaidOut = true;
    }

    /* keep the controls out of a camera cut-out or the system bars */
    @Override
    public android.view.WindowInsets onApplyWindowInsets(android.view.WindowInsets in) {
        /* the bars only while they show: hidden, their place is the game's */
        android.graphics.Insets n = in.getInsets(android.view.WindowInsets.Type.systemBars()
                | android.view.WindowInsets.Type.displayCutout());
        int l = n.left, t = n.top, r = n.right, b = n.bottom;
        if (l != mIl || t != mIt || r != mIr || b != mIb) {
            mIl = l; mIt = t; mIr = r; mIb = b;
            if (mW > 0) { layout(); invalidate(); }
        }
        return super.onApplyWindowInsets(in);
    }

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        mW = w; mH = h;
        layout();
    }

    /* the settings and whether a player is in control, a few times a second */
    private void tick() {
        postDelayed(new Runnable() {
            @Override public void run() {
                if (!mLayoutLoaded) layoutLoad();
                int on, alpha, size, look, play, style, tap;
                try {
                    on = MainActivity.nativeSettingValue("touch_controls");
                    alpha = MainActivity.nativeSettingValue("touch_opacity");
                    size = MainActivity.nativeSettingValue("touch_size");
                    look = MainActivity.nativeSettingValue("touch_look");
                    tap = MainActivity.nativeSettingValue("touch_double_tap");
                    play = nativeTouchInPlay();
                    style = nativeBtnStyle();
                } catch (Throwable t) { on = -1; alpha = 50; size = 100; look = 100; play = 0; style = 0; tap = 0; }
                boolean redraw = false;
                if (on >= 0 && (on != 0) != mEnabled) { mEnabled = on != 0; releaseAll(); redraw = true; }
                if (alpha > 0 && alpha != mAlpha) { mAlpha = alpha; redraw = true; }
                if (size > 0 && size != mSize) { mSize = size; layout(); redraw = true; }
                if (look > 0) mLook = look;
                mDoubleTap = tap > 0;
                if (style != mStyle) { mStyle = style; redraw = true; }
                if ((play != 0) != mInPlay) {
                    mInPlay = play != 0;
                    releaseAll();               /* a held button or stick does not carry into the other layout */
                    if (!mEdit) mBtns = mInPlay ? mPlay : mMenu;
                    redraw = true;
                }
                if (redraw) invalidate();
                postDelayed(this, 200);
            }
        }, 200);
    }

    /* a controller was used: step aside until the screen is touched */
    void padUsed() {
        if (mAway || !mEnabled || mEdit) return;
        mAway = true;
        releaseAll();
        invalidate();
    }

    private boolean shown() { return mEdit || (mEnabled && !mAway); }

    private void releaseAll() {
        for (int i = 0; i < mKind.length; i++) { mKind[i] = F_NONE; mOn[i] = null; }
        for (Btn b : mPlay) b.held = 0;
        for (Btn b : mMenu) b.held = 0;
        mStickId = -1;
        mLx = mLy = 0;
        java.util.Arrays.fill(mFire, false);
        mFireHeld = 0; mFireUntil = 0; mTapUpAt = 0;
        send();
    }

    private void send() {
        int w = 0, a = 0;
        if (shown() && !mEdit) {
            for (Btn b : mBtns) if (b.held > 0) { w |= b.wbit; a |= b.abit; }
            if (mInPlay && (mFireHeld > 0 || android.os.SystemClock.uptimeMillis() < mFireUntil)) a |= RT;
        }
        try { nativeTouchPad(w, a, mLx, mLy, shown()); } catch (Throwable t) { }
    }

    private Btn hit(float x, float y) {
        Btn best = null;
        float bd = Float.MAX_VALUE;
        for (Btn b : mBtns) {
            if (b.stick() && !mEdit) continue;      /* anywhere on its side is the stick, behind the buttons */
            float dx = x - b.cx, dy = y - b.cy, rr = b.pr * 1.2f, d = (dx * dx + dy * dy) / (rr * rr);
            if (d <= 1 && d < bd) { bd = d; best = b; }
        }
        return best;
    }

    private void stickTo(float x, float y) {
        float dx = x - mStickX, dy = y - mStickY, d = (float) Math.sqrt(dx * dx + dy * dy);
        if (d > mStickR) { dx *= mStickR / d; dy *= mStickR / d; }
        mKnobX = mStickX + dx; mKnobY = mStickY + dy;
        mLx = Math.round(dx / mStickR * 32767);
        mLy = Math.round(-dy / mStickR * 32767);        /* the pad's y points up */
    }

    /* The thumb on the stick moves with every touch sample, and each picture of the controls costs the GPU a turn
     * between the game's frames. The knob is drawn again only after 3 dp, at most every KNOB_MS; what the game gets
     * is exact either way (send). */
    private static final int KNOB_MS = 22;
    private float mDrawnX, mDrawnY;
    private long mDrawnAt;
    private boolean mKnobLate;
    private final Runnable mKnobDraw = new Runnable() { @Override public void run() { mKnobLate = false; invalidate(); } };
    private void knobMoved() {
        float dx = mKnobX - mDrawnX, dy = mKnobY - mDrawnY, step = 3 * mDensity;
        if (mKnobLate || dx * dx + dy * dy < step * step) return;
        long wait = mDrawnAt + KNOB_MS - android.os.SystemClock.uptimeMillis();
        if (wait <= 0) invalidate();
        else { mKnobLate = true; postDelayed(mKnobDraw, wait); }
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        if (mEdit) return !mLaidOut || editTouch(ev);
        if (!mEnabled) return false;                    /* off: the touches are the game window's */
        int act = ev.getActionMasked(), idx = ev.getActionIndex();
        if (mAway && (act == MotionEvent.ACTION_DOWN)) {    /* back after a controller */
            mAway = false;
            invalidate();
        }
        if (!mLaidOut) return true;
        switch (act) {
        case MotionEvent.ACTION_DOWN:
        case MotionEvent.ACTION_POINTER_DOWN: {
            int id = ev.getPointerId(idx);
            if (id >= mKind.length) break;
            float x = ev.getX(idx), y = ev.getY(idx);
            Btn b = hit(x, y), st = stick();
            long now = android.os.SystemClock.uptimeMillis();
            mLastX[id] = x; mLastY[id] = y;
            mDownAt[id] = now; mMoved[id] = 0; mFire[id] = false;
            if (b != null) {
                mKind[id] = F_BTN; mOn[id] = b; b.held++;
                if (mInPlay && b.abit == RT) {          /* a quick tap still fires one shot (SHOT_MS) */
                    mFireUntil = now + SHOT_MS;
                    postDelayed(new Runnable() { @Override public void run() { send(); } }, SHOT_MS + 5);
                }
            } else if (mInPlay && st != null && stickSide(st, x)) {
                if (mStickId < 0 && y > Math.min(mH * 0.25f, st.cy - st.pr)) {
                    mKind[id] = F_STICK; mStickId = id;
                    mStickX = x; mStickY = y; mKnobX = x; mKnobY = y; mLx = mLy = 0;
                }
            } else if (mInPlay) {
                mKind[id] = F_LOOK;
                /* the second tap of a double tap, near the first: the trigger, held while this finger stays down */
                float near = 70 * mDensity, ddx = x - mTapX, ddy = y - mTapY;
                if (mDoubleTap && mTapUpAt != 0 && now - mTapUpAt <= DOUBLE_MS && ddx * ddx + ddy * ddy <= near * near) {
                    mFire[id] = true; mFireHeld++; mTapUpAt = 0;
                }
            }
            send();
            invalidate();
            break;
        }
        case MotionEvent.ACTION_MOVE: {
            float ldx = 0, ldy = 0;
            for (int i = 0; i < ev.getPointerCount(); i++) {
                int id = ev.getPointerId(i);
                if (id >= mKind.length) continue;
                float x = ev.getX(i), y = ev.getY(i);
                if (mKind[id] == F_STICK) stickTo(x, y);
                else if (mKind[id] == F_LOOK || (mKind[id] == F_BTN && mOn[id] != null && mOn[id].look)) {
                    /* on Fire, a thumb's wobble as it taps does not move the aim: only a drag does */
                    if (mKind[id] == F_LOOK || mMoved[id] > 8 * mDensity) { ldx += x - mLastX[id]; ldy += y - mLastY[id]; }
                    mMoved[id] += Math.abs(x - mLastX[id]) + Math.abs(y - mLastY[id]);
                }
                mLastX[id] = x; mLastY[id] = y;
            }
            if (ldx != 0 || ldy != 0) {
                /* 0.25 degrees per dp at look speed 100 % (a 720 dp wide phone: a swipe across turns 180) */
                float k = 0.25f / mDensity * mLook / 100f;
                try { nativeTouchLook(ldx * k, -ldy * k); } catch (Throwable t) { }
            }
            send();
            if (mStickId >= 0) knobMoved();
            break;
        }
        case MotionEvent.ACTION_UP:
        case MotionEvent.ACTION_POINTER_UP:
        case MotionEvent.ACTION_CANCEL: {
            int from = act == MotionEvent.ACTION_CANCEL ? 0 : idx, to = act == MotionEvent.ACTION_CANCEL ? ev.getPointerCount() : idx + 1;
            for (int i = from; i < to; i++) {
                int id = ev.getPointerId(i);
                if (id >= mKind.length) continue;
                if (mKind[id] == F_BTN && mOn[id] != null && mOn[id].held > 0) mOn[id].held--;
                if (mKind[id] == F_BTN && mOn[id] != null && mOn[id].key.equals(GEAR) && act != MotionEvent.ACTION_CANCEL
                        && hit(ev.getX(i), ev.getY(i)) == mOn[id])       /* let go on it */
                    MainActivity.openMenu();
                if (mKind[id] == F_STICK) { mStickId = -1; mLx = mLy = 0; }
                if (mKind[id] == F_LOOK && act != MotionEvent.ACTION_CANCEL) {
                    long now = android.os.SystemClock.uptimeMillis();
                    if (mFire[id]) {
                        mFireHeld = Math.max(0, mFireHeld - 1);
                        /* a quick second tap still fires one shot: the trigger stays down long enough to be seen */
                        if (now - mDownAt[id] < SHOT_MS) {
                            mFireUntil = mDownAt[id] + SHOT_MS;
                            postDelayed(new Runnable() { @Override public void run() { send(); } }, mFireUntil - now + 5);
                        }
                    } else if (now - mDownAt[id] <= TAP_MS && mMoved[id] <= 14 * mDensity) {
                        mTapUpAt = now; mTapX = ev.getX(i); mTapY = ev.getY(i);     /* a tap: the first of a double */
                    }
                }
                if (mFire[id] && act == MotionEvent.ACTION_CANCEL) mFireHeld = Math.max(0, mFireHeld - 1);
                mFire[id] = false;
                mKind[id] = F_NONE; mOn[id] = null;
            }
            send();
            invalidate();
            break;
        }
        }
        return true;
    }

    @Override
    protected void onDraw(Canvas c) {
        if (!shown() || !mLaidOut) return;
        mDrawnX = mKnobX; mDrawnY = mKnobY; mDrawnAt = android.os.SystemClock.uptimeMillis();
        int a = Math.round(255 * mAlpha / 100f);
        float u = u();
        mEdge.setStrokeWidth(2 * u);
        if (mEdit) {        /* the game dimmed, the controls plain to see */
            c.drawColor(0x90000000);
            a = Math.max(a, 170);
            if (mSel != null) {
                mFill.setColor(0x2A5A9A); mFill.setAlpha(150);
                c.drawCircle(mSel.cx, mSel.cy, mSel.pr + 5 * mDensity, mFill);
                mEdge.setColor(0xFFC83D); mEdge.setAlpha(255);
                c.drawCircle(mSel.cx, mSel.cy, mSel.pr + 5 * mDensity, mEdge);
            }
        }
        Btn st = stick();
        if (st != null) {   /* the stick: where the thumb is, or its resting place */
            float sx = mStickId >= 0 ? mStickX : st.cx, sy = mStickId >= 0 ? mStickY : st.cy;
            float kx = mStickId >= 0 ? mKnobX : sx, ky = mStickId >= 0 ? mKnobY : sy;
            mFill.setColor(0x000000); mFill.setAlpha(a * 2 / 5);
            c.drawCircle(sx, sy, mStickR, mFill);
            mEdge.setColor(0xFFFFFF); mEdge.setAlpha(a);
            c.drawCircle(sx, sy, mStickR, mEdge);
            mFill.setColor(0xFFFFFF); mFill.setAlpha(Math.min(255, a * (mStickId >= 0 ? 4 : 3) / 4));
            c.drawCircle(kx, ky, mStickR * 0.42f, mFill);
        }
        for (Btn b : mBtns) {
            if (b.stick()) continue;
            boolean down = b.held > 0;
            mFill.setColor(down ? 0x4A90E2 : 0x000000);
            mFill.setAlpha(down ? Math.min(255, a * 3 / 2) : a * 2 / 5);
            c.drawCircle(b.cx, b.cy, b.pr, mFill);
            mEdge.setColor(0xFFFFFF); mEdge.setAlpha(a);
            c.drawCircle(b.cx, b.cy, b.pr, mEdge);
            mText.setColor(0xFFFFFF); mText.setAlpha(Math.min(255, a * 3 / 2));
            mSmall.setColor(0xFFFFFF); mSmall.setAlpha(Math.min(255, a * 3 / 2));
            if (b.key.equals(GEAR)) { gear(c, b.cx, b.cy, b.pr * 0.58f, mText); continue; }
            String letter = face(b.letter), label = face(b.label);
            if (!letter.isEmpty() && !label.isEmpty()) {
                mText.setTextSize(b.pr * 0.62f);
                c.drawText(letter, b.cx, b.cy + b.pr * 0.12f, mText);
                mSmall.setTextSize(Math.max(9 * mDensity, b.pr * 0.30f));
                c.drawText(label, b.cx, b.cy + b.pr * 0.55f, mSmall);
            } else {
                String t = letter.isEmpty() ? label : letter;
                Paint p = b.letter.isEmpty() ? mSmall : mText;
                p.setTextSize(b.letter.isEmpty() ? Math.max(9 * mDensity, b.pr * 0.42f) : b.pr * 0.8f);
                Paint.FontMetrics fm = p.getFontMetrics();
                c.drawText(t, b.cx, b.cy - (fm.ascent + fm.descent) / 2, p);
            }
        }
    }

    /* a gear of eight teeth with a hole in the middle, r to the teeth's tips */
    private final android.graphics.Path mGear = new android.graphics.Path();
    private void gear(Canvas c, float x, float y, float r, Paint p) {
        mGear.rewind();
        mGear.setFillType(android.graphics.Path.FillType.EVEN_ODD);
        for (int i = 0; i < 32; i++) {
            /* each tooth: up its side, along its top, down, along the ring */
            double at = Math.PI / 4 * (i / 4 + new double[] { -0.29, -0.17, 0.17, 0.29 }[i % 4]);
            float q = i % 4 == 1 || i % 4 == 2 ? r : r * 0.74f;
            float px = x + (float) (q * Math.sin(at)), py = y - (float) (q * Math.cos(at));
            if (i == 0) mGear.moveTo(px, py); else mGear.lineTo(px, py);
        }
        mGear.close();
        mGear.addCircle(x, y, r * 0.34f, android.graphics.Path.Direction.CW);
        c.drawPath(mGear, p);
    }

    /* a button's Xbox name in the prompts' style (h2_buttons.c's icons, issue #53): PlayStation's shapes and L2/R2,
     * L3/R3, Options, Share/Create; Nintendo by position (the bottom button is B, the right A, the left Y, the top X),
     * ZL/ZR, +, -. Keyboard prompts keep the Xbox names. The action labels (JUMP, PAUSE...) stay. */
    private String face(String s) {
        switch (mStyle) {
        case 1: case 4:
            switch (s) {
            case "A": return "\u2715";
            case "B": return "\u25CB";
            case "X": return "\u25A1";
            case "Y": return "\u25B3";
            case "LT": return "L2";
            case "RT": return "R2";
            case "LS": return "L3";
            case "RS": return "R3";
            case "START": return "OPTIONS";
            case "BACK": return mStyle == 4 ? "CREATE" : "SHARE";
            default: return s;
            }
        case 2: case 5:
            switch (s) {
            case "A": return "B";
            case "B": return "A";
            case "X": return "Y";
            case "Y": return "X";
            case "LT": return "ZL";
            case "RT": return "ZR";
            case "START": return "+";
            case "BACK": return "\u2212";
            default: return s;
            }
        default:
            return s;
        }
    }
}
