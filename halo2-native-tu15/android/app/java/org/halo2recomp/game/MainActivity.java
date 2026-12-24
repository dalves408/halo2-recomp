package org.halo2recomp.game;

import android.app.Dialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLControllerManager;

/* SDL2's activity running libmain.so (the game; SDL2 is linked into it statically), and the settings menu (the PC's
 * F1 menu): opened by the system Back button or a controller's Back held with Start (app_menu.c). */
public class MainActivity extends SDLActivity {
    private static MainActivity sSelf;
    /* the language the game started with (its text takes a new one only at a start), and the one the player already
     * said NO to restarting for: the menu asks to restart when it closes with a new language (askRestart) */
    private static int sLangStart = -1, sLangAsked = -1;
    private SettingsMenu mMenu;
    private TextView mFps;
    private TouchPad mTouch;
    private TouchEditor mEditor;        /* Edit touch controls, while it is open */
    private int mFpsFrames;
    private long mFpsAt;

    /* app_menu.c */
    static native void nativeMenuShown(boolean on);
    static native String nativeSettingsGet();
    static native void nativeSettingSet(String name, int value);
    static native int nativeSettingValue(String name);
    static native int nativeVoicePacks();
    static native void nativeGyro(int kind, float x, float y, float z, float dt);
    /* h2_maps.c, a server's maps this game lacks: "kind\ntitle\nquestion" or null; the answer; a line to show or null */
    static native String nativeMapsAsk();
    static native void nativeMapsAnswer(int kind, boolean yes);
    static native String nativeMapsNote();
    static native int nativeFrameCount();
    static native int nativeShaderBuild();
    static native void nativeShaderSkip();
    static native void nativeQuitGame();
    static native String nativeServerAddress();
    static native void nativeServerAddressSet(String addr);
    static native String nativeTr(String en);
    /* the text in the Language setting's language (the game's table, h2_lang.c); the English when it has none */
    static String tr(String en) {
        try { String t = nativeTr(en); return t != null ? t : en; } catch (Throwable e) { return en; }
    }
    /* app_texpack.c: the hi-res texture pack installer (TexturePackJob) */
    static native String nativeTexPackParts();
    static native String nativeInstallDir();
    static native String nativeTexUnpack(String archive, String dest);
    static native long nativeTexUnpacked(boolean reset);
    static native void nativeTexStop();
    static native void nativeTexInstalled();

    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }

    @Override
    protected void onCreate(Bundle state) {
        {   /* the whole screen, the camera cutout's edge too (a phone kept a 77-pixel strip free of it) */
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(lp);
        }
        {   /* game files on a removable card (copied in on a PC): the native side runs from that folder (app_android.c) */
            java.io.File[] dirs = getExternalFilesDirs(null);   /* also creates the app's folder on each volume */
            for (int i = 1; dirs != null && i < dirs.length; i++)
                if (dirs[i] != null && new java.io.File(dirs[i], "game_files/default.xbe").exists()) {
                    try { android.system.Os.setenv("H2_CARD_DIR", dirs[i].getAbsolutePath(), true); }
                    catch (android.system.ErrnoException e) { }
                    break;
                }
        }
        super.onCreate(state);
        sSelf = this;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);   /* no screen-off mid-match */
        /* For an app with an old theme the system paints the navigation bar's place black over the whole window, and
         * went on doing so with the bar hidden: a black strip under the game (90 rows on the onn, Android 14; the user,
         * 2026-12-21). An app that draws that place itself does not get it. */
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        getWindow().setNavigationBarColor(Color.TRANSPARENT);
        getWindow().setStatusBarColor(Color.TRANSPARENT);
        getWindow().setNavigationBarContrastEnforced(false);
        mTouch = new TouchPad(this);    /* the on-screen controls, under the FPS text */
        addContentView(mTouch, new android.widget.FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        fpsStart();
        buildStart();
        mGyro = new GyroSource(this);
    }

    /* gyro aiming with the device's own sensor (GyroSource, issue #56) */
    private GyroSource mGyro;
    boolean hasGyro() { return mGyro != null && mGyro.present(); }
    @Override protected void onResume() { super.onResume(); if (mGyro != null) mGyro.front(true); }
    @Override protected void onPause() { if (mGyro != null) mGyro.front(false); super.onPause(); }

    /* PREPARING SHADERS (the PC's and Linux's first-start panel): while the starter list's shaders are built the
     * game waits behind this (app_menu.c nativeShaderBuild holds it); PLAY NOW, or B / Back / Start on a pad, lets
     * it go on and the rest builds in the background. Checked a few times a second for the first minutes. */
    private android.widget.FrameLayout mBuild;
    private android.widget.ProgressBar mBuildBar;
    private TextView mBuildCount;
    private long mBuildUntil;

    private void buildSkip() {
        try { nativeShaderSkip(); } catch (Throwable t) { }
        if (mBuild != null) mBuild.setVisibility(android.view.View.GONE);
    }

    private void buildStart() {
        final float dp = getResources().getDisplayMetrics().density;
        mBuild = new android.widget.FrameLayout(this);
        mBuild.setBackgroundColor(0xFF000000);
        mBuild.setClickable(true);                  /* the touch controls under it get nothing */
        mBuild.setVisibility(android.view.View.GONE);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xFF0A1836);
        bg.setStroke((int) (2 * dp), 0xFF4A8FE0);
        bg.setCornerRadius(6 * dp);
        box.setBackground(bg);
        int pad = (int) (22 * dp);
        box.setPadding(pad, pad, pad, pad);
        TextView title = new TextView(this);
        title.setText(tr("PREPARING SHADERS"));
        title.setTextColor(0xFFF0F4FA);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 24);
        box.addView(title);
        TextView sub = new TextView(this);
        sub.setText(tr("Building shaders so the game plays smoothly."));
        sub.setTextColor(0xFFC8D4E6);
        sub.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 15);
        sub.setPadding(0, (int) (6 * dp), 0, (int) (14 * dp));
        box.addView(sub);
        mBuildBar = new android.widget.ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        mBuildBar.setMax(1000);
        mBuildBar.setProgressTintList(android.content.res.ColorStateList.valueOf(0xFF7CC8FF));
        mBuildBar.setProgressBackgroundTintList(android.content.res.ColorStateList.valueOf(0xFF1C3566));
        box.addView(mBuildBar, new LinearLayout.LayoutParams((int) (360 * dp), (int) (14 * dp)));
        mBuildCount = new TextView(this);
        mBuildCount.setTextColor(0xFFF0F4FA);
        mBuildCount.setTypeface(Typeface.DEFAULT_BOLD);
        mBuildCount.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 15);
        mBuildCount.setPadding(0, (int) (8 * dp), 0, (int) (16 * dp));
        box.addView(mBuildCount);
        TextView play = new TextView(this);
        play.setText(tr("PLAY NOW"));
        play.setTextColor(0xFF0A1836);
        play.setTypeface(Typeface.DEFAULT_BOLD);
        play.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 16);
        GradientDrawable pb = new GradientDrawable();
        pb.setColor(0xFF7CC8FF);
        pb.setCornerRadius(4 * dp);
        play.setBackground(pb);
        play.setPadding((int) (26 * dp), (int) (10 * dp), (int) (26 * dp), (int) (10 * dp));
        play.setOnClickListener(new android.view.View.OnClickListener() {
            @Override public void onClick(android.view.View v) { buildSkip(); }
        });
        box.addView(play);
        TextView hint = new TextView(this);
        hint.setText(tr("First start only. PLAY NOW (or B on a controller): the rest builds while you play."));
        hint.setTextColor(0xFF8FA4C4);
        hint.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 12);
        hint.setGravity(Gravity.CENTER);
        hint.setPadding(0, (int) (14 * dp), 0, 0);
        box.addView(hint);
        mBuild.addView(box, new android.widget.FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        addContentView(mBuild, new android.widget.FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        mBuildUntil = android.os.SystemClock.uptimeMillis() + 180000;   /* the build starts within seconds of launch */
        mBuild.postDelayed(new Runnable() {
            @Override public void run() {
                int st;
                try { st = nativeShaderBuild(); } catch (Throwable t) { st = -1; }
                if (st >= 0) {
                    int done = st >>> 16, total = st & 0xFFFF;
                    mBuildBar.setProgress(total > 0 ? (int) (done * 1000L / total) : 0);
                    mBuildCount.setText(String.format(tr("%d of %d"), done, total));
                    if (mBuild.getVisibility() != android.view.View.VISIBLE) {
                        mBuild.setVisibility(android.view.View.VISIBLE);
                        mBuild.bringToFront();
                    }
                    mBuildUntil = android.os.SystemClock.uptimeMillis() + 5000;   /* until it ends, and a little more */
                } else if (mBuild.getVisibility() != android.view.View.GONE)
                    mBuild.setVisibility(android.view.View.GONE);
                if (android.os.SystemClock.uptimeMillis() < mBuildUntil) mBuild.postDelayed(this, 250);
            }
        }, 250);
    }

    /* a question in the app's dark look (the app's own theme gives Android 2's white lists) */
    static android.app.AlertDialog.Builder dialog(android.content.Context c) {
        return new android.app.AlertDialog.Builder(c, android.R.style.Theme_Material_Dialog_Alert);
    }

    /* Edit touch controls (TouchEditor), from the settings menu's row: the game stays held as behind the menu */
    void openEditor() {
        if (mEditor != null || mTouch == null) return;
        nativeMenuShown(true);
        mEditor = new TouchEditor(this, mTouch);
        addContentView(mEditor, new android.widget.FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
    }

    void editorClosed() {
        if (mEditor == null) return;
        ((ViewGroup) mEditor.getParent()).removeView(mEditor);
        mEditor = null;
        nativeMenuShown(false);
    }

    /* A controller in use puts the touch controls away (TouchPad.padUsed) until the screen is touched again. */
    private static boolean padSource(int src) {
        return (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
               (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent ev) {
        if (mBuild != null && mBuild.getVisibility() == android.view.View.VISIBLE) {
            int k = ev.getKeyCode();
            if (k == KeyEvent.KEYCODE_BACK || k == KeyEvent.KEYCODE_BUTTON_B || k == KeyEvent.KEYCODE_BUTTON_START ||
                k == KeyEvent.KEYCODE_ESCAPE) {
                if (ev.getAction() == KeyEvent.ACTION_UP) buildSkip();
                return true;
            }
        }
        if (mEditor != null && (ev.getKeyCode() == KeyEvent.KEYCODE_BACK || ev.getKeyCode() == KeyEvent.KEYCODE_ESCAPE)) {
            if (ev.getAction() == KeyEvent.ACTION_UP) mEditor.close(true);
            return true;
        }
        if (mTouch != null && padSource(ev.getSource()) && ev.getAction() == KeyEvent.ACTION_DOWN &&
            ev.getKeyCode() != KeyEvent.KEYCODE_BACK)
            mTouch.padUsed();
        return super.dispatchKeyEvent(ev);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent ev) {
        if (mTouch != null && padSource(ev.getSource())) {
            /* a stick pushed (not a resting stick's small noise) */
            int[] axes = { MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ,
                           MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y, MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_RTRIGGER };
            for (int axis : axes)
                if (Math.abs(ev.getAxisValue(axis)) > 0.5f) { mTouch.padUsed(); break; }
        }
        return super.dispatchGenericMotionEvent(ev);
    }

    /* The menu's Display FPS: frames shown per second (the renderer's presents, nativeFrameCount), in the top left
     * corner over the game, twice a second. Green at 55 and up, yellow from 28, red below (the PC's debug counter). */
    private void fpsStart() {
        mFps = new TextView(this);
        mFps.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 15);
        mFps.setTypeface(Typeface.DEFAULT_BOLD);
        mFps.setShadowLayer(3f, 1f, 1f, Color.BLACK);
        int p = (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, 6, getResources().getDisplayMetrics());
        mFps.setPadding(p, p / 2, p, p / 2);
        mFps.setBackgroundColor(0x66000000);
        mFps.setVisibility(android.view.View.GONE);
        android.widget.FrameLayout.LayoutParams lp = new android.widget.FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP | Gravity.START);
        lp.leftMargin = lp.topMargin = 2 * p;
        addContentView(mFps, lp);
        mFps.postDelayed(new Runnable() {
            @Override public void run() {
                int on, frames;
                mapsTick();
                try { on = nativeSettingValue("show_fps"); frames = nativeFrameCount(); }
                catch (Throwable t) { on = 0; frames = 0; }
                long now = android.os.SystemClock.uptimeMillis();
                if (on == 1) {
                    if (mFpsAt != 0 && now > mFpsAt) {
                        int fps = Math.round((frames - mFpsFrames) * 1000f / (now - mFpsAt));
                        mFps.setText(fps + " FPS");
                        mFps.setTextColor(fps >= 55 ? 0xFF5AE66E : fps >= 28 ? 0xFFFAD23C : 0xFFFA5046);
                        mFps.setVisibility(android.view.View.VISIBLE);
                    }
                } else if (mFps.getVisibility() != android.view.View.GONE)
                    mFps.setVisibility(android.view.View.GONE);
                mFpsFrames = frames;
                mFpsAt = now;
                mFps.postDelayed(this, 500);
            }
        }, 500);
    }

    /* The menu takes the window focus: SDL would take that as the app going to the background (the game's window
     * let go, sound paused). The game keeps running under the menu instead (app_menu.c pauses a campaign itself). */
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        if (!hasFocus && ((mMenu != null && mMenu.isShowing()) || mEditor != null)) return;     /* or the editor's lists */
        super.onWindowFocusChanged(hasFocus);
    }

    /* from the game's SDL thread (app_menu.c app_menu_request) */
    public static void openMenu() {
        show();
    }

    private static void show() {
        final MainActivity a = sSelf;
        if (a == null) return;
        a.runOnUiThread(() -> {
            if (a.mMenu != null && a.mMenu.isShowing()) return;
            if (sLangStart < 0) {
                try { sLangStart = nativeSettingValue("language"); } catch (Throwable t) { }
            }
            a.mMenu = new SettingsMenu(a);
            a.mMenu.setOnDismissListener(d -> a.askRestart());
            Window w = a.mMenu.getWindow();
            /* added without focus so the system bars stay hidden, given the game's full-screen look, then focus */
            if (w != null) w.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
            a.mMenu.show();
            if (w != null) {
                w.getDecorView().setSystemUiVisibility(a.getWindow().getDecorView().getSystemUiVisibility());
                w.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
            }
        });
    }

    /* Voice packs (SettingsMenu): the player's disc of another region, copied by VoicesActivity in a process of its own.
     * It has no libmain, so its texts go along in the menu's language. */
    private static final int REQ_VOICES = 71;
    private static final String[] VOICE_TEXT = { "Voice packs",
        "Pick the disc image (.iso or .xiso) of your own Halo 2 disc with the voices you want. The campaign's voices are "
        + "copied from it and checked: about 3.5 GB, a few minutes.",
        "Choose the disc image", "Cancel", "Copying the voices...",
        "This disc is not known yet. Which language does it speak?",
        "This is the English disc: its voices are already in the game.",
        "This is not a Halo 2 disc, or the image is incomplete.",
        "Not enough free space for the voices (about 3.5 GB).", "The disc could not be read.",
        "This device has no file picker." };

    void openVoices() {
        android.content.Intent i = new android.content.Intent(this, VoicesActivity.class);
        String[] t = new String[VOICE_TEXT.length];
        for (int k = 0; k < t.length; k++) t[k] = tr(VOICE_TEXT[k]);
        i.putExtra("text", t);
        i.putExtra("install", nativeInstallDir());
        startActivityForResult(i, REQ_VOICES);
    }

    @Override
    protected void onActivityResult(int req, int res, android.content.Intent data) {
        super.onActivityResult(req, res, data);
        if (req != REQ_VOICES || res != RESULT_OK || data == null) return;
        int lang = data.getIntExtra("lang", -1);
        if (lang < 0) return;
        if (sLangStart < 0) sLangStart = nativeSettingValue("language");
        nativeSettingSet("language", lang);
        if (lang == sLangStart) sLangStart = 100;     /* the language it runs in: its new voices still need a restart */
        sLangAsked = -1;
        askRestart();
    }

    /* The menu closed with a new language: "RESTART GAME" (the PC's F1 menu asks the same, overlay.c open_restart).
     * YES ends the game as Quit game does and RestartActivity (its own process) opens the app again. */
    private android.app.AlertDialog mMapsAsking;
    private TextView mMapsLine;
    private long mMapsLineUntil;

    /* twice a second: a community map to download or the maps of a disc this game lacks, and a download's progress */
    private void mapsTick() {
        String line, ask;
        try {
            line = nativeMapsNote();
            ask = mMenu != null && mMenu.isShowing() ? null : nativeMapsAsk();
            if (mMapsAsking != null) {
                if (ask == null) mMapsAsking.dismiss();         /* the lobby is over: the question goes with it */
                ask = null;
            }
        } catch (Throwable t) { return; }
        if (line != null) {
            if (mMapsLine == null) {        /* one steady line at the bottom (a toast fades in and out at each percent) */
                int p = (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, 10, getResources().getDisplayMetrics());
                mMapsLine = new TextView(this);
                mMapsLine.setTextSize(TypedValue.COMPLEX_UNIT_DIP, 17);
                mMapsLine.setTypeface(Typeface.DEFAULT_BOLD);
                mMapsLine.setTextColor(Color.WHITE);
                mMapsLine.setPadding(2 * p, p, 2 * p, p);
                mMapsLine.setBackgroundColor(0xE0061836);
                android.widget.FrameLayout.LayoutParams lp = new android.widget.FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
                lp.bottomMargin = 2 * p;
                addContentView(mMapsLine, lp);
            }
            mMapsLine.setText(line);
            mMapsLine.setVisibility(android.view.View.VISIBLE);
            mMapsLineUntil = android.os.SystemClock.uptimeMillis() + 6000;
        } else if (mMapsLine != null && android.os.SystemClock.uptimeMillis() > mMapsLineUntil)
            mMapsLine.setVisibility(android.view.View.GONE);
        if (ask == null) return;
        String[] s = ask.split("\n", 3);
        if (s.length < 3) return;
        final int kind = Integer.parseInt(s[0]);
        final boolean[] yes = { false };
        android.app.AlertDialog.Builder b = dialog(this).setTitle(s[1]).setMessage(s[2]);
        if (kind == 1) b.setPositiveButton(tr("DOWNLOAD"), (x, w) -> yes[0] = true).setNegativeButton(tr("NOT NOW"), null);
        else b.setPositiveButton(android.R.string.ok, null);
        android.app.AlertDialog d = b.create();
        mMapsAsking = d;
        d.setOnDismissListener(x -> { mMapsAsking = null; nativeMapsAnswer(kind, yes[0]); });
        d.show();
        if (d.getButton(android.app.AlertDialog.BUTTON_POSITIVE) != null)
            d.getButton(android.app.AlertDialog.BUTTON_POSITIVE).requestFocus();
    }

    private void askRestart() {
        int lang;
        try { lang = nativeSettingValue("language"); } catch (Throwable t) { return; }
        if (sLangStart < 0 || lang < 0 || lang == sLangStart || lang == sLangAsked) return;
        sLangAsked = lang;
        android.app.AlertDialog d = dialog(this)
                .setTitle(tr("RESTART GAME"))
                .setMessage(tr("Restart Halo 2 now to use the new language?"))
                .setPositiveButton(tr("YES"), (x, w) -> {
                    android.content.Intent i = new android.content.Intent(this, RestartActivity.class);
                    i.putExtra(RestartActivity.EXTRA_PID, android.os.Process.myPid());
                    i.addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK);
                    startActivity(i);
                    nativeQuitGame();
                })
                .setNegativeButton(tr("NO"), null)
                .create();
        d.show();
        if (d.getButton(android.app.AlertDialog.BUTTON_POSITIVE) != null)
            d.getButton(android.app.AlertDialog.BUTTON_POSITIVE).requestFocus();   /* YES first, as on the PC */
    }
}
