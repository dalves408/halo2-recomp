package org.halo2recomp.game;

import android.app.Dialog;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import java.util.ArrayList;
import org.libsdl.app.SDLControllerManager;

/* The settings menu (the system Back button, or Back + Start on a controller; app_menu.c). Four pages (the user,
 * 2026-12-21: "less cluttered and more user friendly"): Display, Game, Controls, Online; a line a setting, its name on
 * the left and a switch, a slider or arrows on the right; Resume and Quit game always in view at the bottom.
 * Touch: tap a tab, a switch's line, an arrow, or drag a slider. Controller: D-pad or left stick, left / right change,
 * A chooses, L1 / R1 turn the page, B / Back / Start close. */
final class SettingsMenu extends Dialog {
    static final class Row {
        String key, label, help;
        int value, lo, hi, step, page;
        boolean action;
        LinearLayout line;
        TextView name, val, left, right;
        SeekBar bar;
        Toggle toggle;
    }

    private static final int C_PANEL = 0xF20A1A33, C_EDGE = 0xFF4A7BC0, C_TITLE = 0xFFDDEBFF, C_TEXT = 0xFFC4D6EF,
            C_SEL_BG = 0xFF1E4680, C_SEL_TEXT = 0xFFFFFFFF, C_HELP = 0xFF8FB0D8, C_BTN = 0xFF1B3560, C_ON = 0xFF2A5A9A;
    private static final String[] PAGES = { "Display", "Game", "Controls", "Buttons", "Online", "Audio" };
    /* the Audio page has the microphone only, so it is there where voice chat runs (app_menu.c) */
    private static int sPages;
    private static int pages() {
        if (sPages == 0) sPages = MainActivity.nativeSettingsGet().contains("mic_mode=") ? 6 : 5;
        return sPages;
    }
    /* each page's rows in order; a setting that is on none of them goes to Game */
    private static final String[][] ROWS = {
        { "resolution", "widescreen", "borders", "frame_rate", "show_fps", "hires_textures", "texture_pack" },
        { "fov", "center_crosshair", "motion_blur", "cutscene_fill", "language", "voice_pack", "add_maps", "report", "bot" },
        { "button_prompts", "touch_controls", "touch_layout", "touch_opacity", "touch_size", "touch_look", "touch_double_tap",
          "gyro_aim", "gyro_sens", "gyro_invert_x", "gyro_invert_y" },
        { "pad_jump", "pad_melee", "pad_action", "pad_switch", "pad_grenade_type", "pad_light",
          "pad_fire", "pad_grenade", "pad_crouch", "pad_zoom", "pad_score", "pad_pause", "pad_sticks", "pad_reset" },
        { "public_server", "server_address", "xbox_live" },
        { "mic_mode", "mic_volume", "mic_auto", "mic_noise", "mic_echo" },
    };
    private static int sPage;                   /* the page last open, while the game runs */

    private final MainActivity mAct;
    private final ArrayList<Row> mRows = new ArrayList<>();
    private final TextView[] mTabs = new TextView[PAGES.length];
    private TextView mResume, mQuit, mHelp;
    private ScrollView mScroll;
    private LinearLayout mList;
    /* the chosen line: a place in shown(), then Resume and Quit game after the page's last row */
    private int mSel;
    /* scroll the chosen row into view at the next refresh: only when it was moved with a controller or keys; otherwise the
     * 500 ms refresh pulled a touch user's scrolling back every half second (the user, 2026-12-15) */
    private boolean mScrollTo;
    private boolean mShowSel;                   /* the chosen line is marked: a controller or keys, or a line just tapped */
    private boolean mQuitAsk, mPackAsk;
    private long mStickAt;

    SettingsMenu(MainActivity a) {
        super(a);
        mAct = a;
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        setCanceledOnTouchOutside(true);
    }

    private static String tr(String s) { return MainActivity.tr(s); }
    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v,
                getContext().getResources().getDisplayMetrics()));
    }

    /* an on/off switch, drawn here: Android's own is grey on grey in the app's old theme */
    static final class Toggle extends View {
        boolean on;
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        Toggle(android.content.Context c) { super(c); }
        void set(boolean v) { if (v != on) { on = v; invalidate(); } }
        @Override protected void onDraw(Canvas c) {
            float h = getHeight(), w = getWidth(), r = h / 2;
            p.setColor(on ? 0xFF3D86E0 : 0xFF31435F);
            c.drawRoundRect(0, 0, w, h, r, r, p);
            p.setColor(on ? 0xFFFFFFFF : 0xFF9DB0CC);
            c.drawCircle(on ? w - r : r, r, r * 0.78f, p);
        }
    }

    private static String label(String key) {
        switch (key) {
        case "resolution": return "Resolution";
        case "widescreen": return "Widescreen";
        case "borders": return "Borders";
        case "frame_rate": return "Frame rate";
        case "hires_textures": return "Hi-res textures";
        case "fov": return "Field of view";
        case "center_crosshair": return "Centred crosshair";
        case "motion_blur": return "Motion blur";
        case "cutscene_fill": return "Full-screen cutscenes";
        case "show_fps": return "Display FPS";
        case "bot": return "Bot";
        case "language": return "Language";
        case "public_server": return "Public server";
        case "button_prompts": return "Button prompts";
        case "touch_controls": return "Touch controls";
        case "touch_opacity": return "Touch opacity";
        case "touch_size": return "Touch size";
        case "touch_look": return "Touch aim sensitivity";
        case "touch_double_tap": return "Double tap to fire";
        case "gyro_aim": return "Gyro aim";
        case "gyro_sens": return "Gyro sensitivity";
        case "gyro_invert_x": return "Invert gyro left and right";
        case "gyro_invert_y": return "Invert gyro up and down";
        case "mic_mode": return "Microphone";
        case "mic_volume": return "Microphone volume";
        case "mic_auto": return "Automatic microphone level";
        case "mic_noise": return "Noise reduction";
        case "mic_echo": return "Echo removal";
        case "pad_jump": return "Jump";
        case "pad_melee": return "Melee attack";
        case "pad_action": return "Reload / action";
        case "pad_switch": return "Switch weapon";
        case "pad_grenade_type": return "Switch grenade";
        case "pad_light": return "Flashlight";
        case "pad_fire": return "Fire weapon";
        case "pad_grenade": return "Grenade / left weapon";
        case "pad_crouch": return "Crouch";
        case "pad_zoom": return "Zoom";
        case "pad_score": return "Multiplayer score";
        case "pad_pause": return "Pause";
        case "pad_sticks": return "Thumbsticks";
        default: return key;
        }
    }

    /* the player's own controller buttons (h2_padmap.h): its numbers, the PC's CONTROLLER tab's words */
    private static final String[] PAD = { "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "Left stick click",
            "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "BACK", "START" };
    private static final String[] STICKS = { "As in the profile", "Left moves, right looks", "Right moves, left looks" };
    private static final int[] PAD_DEFAULTS = { 0, 1, 2, 3, 4, 5, 7, 6, 8, 9, 14, 15, 0 };
    private static boolean isPad(Row r) { return r.key.startsWith("pad_") && !r.action; }

    private static String help(String key) {
        if (key.equals("pad_sticks")) return "As in the profile follows Halo 2's own Thumbsticks setting. The other two set it here instead, for every controller.";
        if (key.startsWith("pad_")) return "The button that does this while you play. Changing one here replaces the profile's Button Layout. On PlayStation, A is Cross, B Circle, X Square and Y Triangle.";
        switch (key) {
        case "resolution": return "How sharp the 3D view is. 1x: the Xbox's own size made wider (fastest). Match display: "
                + "as sharp as this screen; costs more GPU, and the game steps down by itself if the GPU falls behind.";
        case "widescreen": return "The shape of the picture. Match display fills this screen; "
                + "the other shapes leave space where it is wider or taller. Changes the next time the game starts.";
        case "borders": return "Fills the space that would be black when the picture's shape is not the screen's. For a picture of your own, see README.txt in the game's borders folder.";
        case "frame_rate": return "60 fps is twice as smooth as the game's own 30. Auto plays at 60 and changes to 30 if this "
                + "device cannot keep up. 30 saves battery.";
        case "hires_textures": return "On: the texture pack's sharper textures (the pack goes in the game's "
                + "textures folder). They load in the background, so a new area shows the game's own for a moment.";
        case "fov": return "How wide the view is, in degrees across a 4:3 picture. 70 is the game's own.";
        case "center_crosshair": return "On: the view looks where you aim, so the crosshair is in the middle of the screen. "
                + "Off: the game's own, a little below the middle.";
        case "motion_blur": return "Blurs the world as the camera turns. The HUD and your weapon stay sharp.";
        case "cutscene_fill": return "On: cutscenes fill the screen (their black bars fall outside it). Off: the game's own bars.";
        case "show_fps": return "Shows the frame rate (frames per second) in the top left corner while you play.";
        case "touch_controls": return "On-screen controls for playing without a controller. They step aside by "
                + "themselves while a controller is used, and come back when you touch the screen.";
        case "touch_opacity": return "How see-through the on-screen controls are: lower shows more of the game.";
        case "touch_size": return "How big the on-screen controls are.";
        case "touch_look": return "How far the view turns as you drag on the right side of the screen.";
        case "touch_double_tap": return "On: a double tap on the right side of the screen fires too; hold the second "
                + "tap to keep firing. Off: only the Fire button fires.";
        case "gyro_aim": return "Tilt the controller or the handheld to aim. It needs a gyro: PlayStation 4 and 5 controllers, Switch controllers and many handhelds have one, Xbox controllers do not. Off in Xbox Live and XLink Kai games.";
        case "gyro_sens": return "How far the view turns for each movement of the controller or handheld.";
        case "gyro_invert_x": return "Turning the controller or handheld to the left looks right.";
        case "mic_mode": return "Off keeps the microphone closed. Always on: others hear you whenever you speak. "
                + "Push to talk: they hear you only while you hold White: LIGHT / TALK on the touch screen.";
        case "mic_volume": return "How loud the other players hear you.";
        case "mic_auto": return "Brings a quiet or a loud voice to the same level by itself.";
        case "mic_noise": return "Keeps fans, hum and other background noise out while you are not speaking. High needs a louder voice.";
        case "mic_echo": return "Takes the game's own sound out of the microphone, for playing without headphones.";
        case "gyro_invert_y": return "Tilting the controller or handheld up looks down.";
        case "language": return "The game's text and this menu. The menu changes at once, the game's text the next "
                + "time the game starts.";
        case "button_prompts": return "The buttons shown in the game's text. Match device follows the controller "
                + "you used last; Switch Pro and Joy-Con show Nintendo's letters by position (B bottom, A right).";
        case "public_server": return "Lists USA West Slayer, the public online server, in System Link's Available Games.";
        case "bot": return "Yes: the bot plays as you (moves, aims and fights by itself; your controls are ignored). "
                + "No: you play. Changes right away.";
        default: return "";
        }
    }

    private static String valueText(Row r) {
        if (r.key.equals("pad_sticks")) return tr(STICKS[r.value % 3]);
        if (isPad(r)) return tr(PAD[r.value & 15]);
        switch (r.key) {
        case "resolution": return r.value != 0 ? tr("Match display") : "1x";
        case "widescreen": {
            final String[] names = { "Off (4:3)", "Match display", "16:9", "16:10", "21:9" };
            return r.value >= 0 && r.value < names.length ? tr(names[r.value]) : "?";
        }
        case "frame_rate": return r.value == 2 ? tr("Auto") : r.value != 0 ? "60 fps" : "30 fps";
        case "bot": return r.value != 0 ? tr("Yes") : tr("No");
        case "language": {
            final String[] names = { "English", "日本語", "Deutsch", "Français", "Español", "Italiano", "한국어", "繁體中文" };
            return r.value >= 0 && r.value < names.length ? names[r.value] : "?";
        }
        case "fov": return r.value + "°" + (r.value == 70 ? tr(" (game's own)") : "");
        case "button_prompts": {    /* h2_buttons.c's numbers; linux_menu.c's names */
            final String[] names = { "Match device", "Xbox", "PlayStation 4", "Switch Pro", "Keyboard",
                                     "PlayStation 5", "Joy-Con", "Retro" };
            return r.value >= 0 && r.value < names.length ? tr(names[r.value]) : "?";
        }
        case "touch_opacity": case "touch_size": case "touch_look": case "gyro_sens": case "mic_volume": return r.value + "%";
        case "mic_mode": return tr(r.value == 2 ? "Push to talk" : r.value == 1 ? "Always on" : "Off");
        case "mic_noise": return tr(r.value == 3 ? "High" : r.value == 2 ? "Medium" : r.value == 1 ? "Low" : "Off");
        case "gyro_aim": return tr(r.value == 2 ? "While zoomed" : r.value == 1 ? "Always" : "Off");
        default: return r.value != 0 ? tr("On") : tr("Off");
        }
    }

    private static boolean isSwitch(Row r) {
        return !r.action && r.lo == 0 && r.hi == 1 && !r.key.equals("resolution") && !r.key.equals("frame_rate");
    }
    private static boolean isSlider(Row r) {
        return !r.action && !isPad(r) && r.step > 0 && (r.hi - r.lo) / r.step >= 4 && !r.key.equals("button_prompts") && !r.key.equals("widescreen") &&
               !r.key.equals("language");
    }

    private void addAction(String key, String label, String help) {
        Row r = new Row();
        r.key = key; r.label = label; r.help = help; r.action = true;
        mRows.add(r);
    }

    private TextView text(float size, int color) {
        TextView t = new TextView(getContext());
        t.setTextSize(TypedValue.COMPLEX_UNIT_DIP, size);
        t.setTextColor(color);
        t.setSingleLine(true);
        return t;
    }

    private void paint(TextView t, boolean on) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(on ? C_ON : C_BTN);
        g.setStroke(dp(1), on ? Color.WHITE : C_EDGE);
        g.setCornerRadius(dp(5));
        t.setBackground(g);
        t.setTextColor(on ? C_SEL_TEXT : C_TITLE);
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        Window w = getWindow();
        w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        w.addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        w.setDimAmount(0.45f);

        for (String part : MainActivity.nativeSettingsGet().split(";")) {
            int eq = part.indexOf('=');
            if (eq <= 0) continue;
            /* the desktop's shader sharing (linux-game/shader_share.c): Android ships the converted desktop list
             * (android/shader_keys_android.bin) and sends nothing */
            if (part.startsWith("share_shaders=")) continue;
            if (part.startsWith("gyro_") && !mAct.hasGyro()) continue;
            if (part.startsWith("show_fps=") && !mAct.isDebugApp()) continue;     /* test builds only */
            String[] v = part.substring(eq + 1).split(",");
            if (v.length < 4) continue;
            Row r = new Row();
            r.key = part.substring(0, eq);
            r.label = label(r.key);
            r.help = help(r.key);
            r.value = Integer.parseInt(v[0]);
            r.lo = Integer.parseInt(v[1]);
            r.hi = Integer.parseInt(v[2]);
            r.step = Integer.parseInt(v[3]);
            mRows.add(r);
        }
        addAction("touch_layout", "Edit touch controls",
                "Move the on-screen controls, change the size of each one, and add or remove them, for playing "
                + "and for the menus.");
        addAction("pad_reset", "Reset to Default", "Every controller button and the thumbsticks back to the game's own.");
        addAction("server_address", "Server address",
                "Games on this Wi-Fi are found by themselves, and over Tailscale once a PC or server in your "
                + "tailnet runs the game. To reach one directly, choose this and type its address (100.x.y.z) or name.");
        if (!(mAct instanceof DownloadActivity)) addAction("xbox_live", "Xbox Live",
                "Your own console's identity and Insignia account, to play over Xbox Live and for Content Download. Halo 2 closes "
                + "to open this page.");
        addAction("voice_pack", "Voice packs",
                "The campaign's voices in another language, from your own Halo 2 disc of that region (its .iso; about "
                + "3.5 GB each). The Language setting then uses them.");
        addAction("add_maps", "Add maps",
                "More multiplayer maps from your own files: the Map Pack disc, the Halo 2 for Windows Vista disc (Uplift and "
                + "District), a maps ZIP, or a folder of maps. Your saves and settings stay as they are.");
        addAction("report", "Report a problem",
                "One file with the game's newest logs, crash details and settings, to share or to attach to a GitHub report. Nothing is "
                + "sent until you send it.");
        addAction("texture_pack", "Hi-res texture pack",
                TexturePackJob.scale() == 4
                ? "Downloads the hi-res texture pack from GitHub: the PC's full 4x pack, which this device can show; about "
                + "7.5 GB once installed. You can keep playing; it resumes if stopped."
                : "Downloads the hi-res texture pack from GitHub (the PC's pack, made smaller for this device as it "
                + "unpacks; about 1.7 GB once installed). You can keep playing; it resumes if stopped.");
        ArrayList<Row> sorted = new ArrayList<>();
        for (int p = 0; p < ROWS.length; p++)
            for (String key : ROWS[p])
                for (Row r : mRows) if (r.key.equals(key)) { r.page = p; sorted.add(r); }
        for (Row r : mRows) if (!sorted.contains(r)) { r.page = 1; sorted.add(r); }
        mRows.clear();
        mRows.addAll(sorted);

        LinearLayout panel = new LinearLayout(getContext());
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setPadding(dp(16), dp(12), dp(16), dp(14));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(C_PANEL);
        bg.setStroke(dp(2), C_EDGE);
        bg.setCornerRadius(dp(8));
        panel.setBackground(bg);

        LinearLayout tabs = new LinearLayout(getContext());
        for (int i = 0; i < pages(); i++) {
            final int page = i;
            TextView t = text(15, C_TITLE);
            t.setText(tr(PAGES[i]));
            t.setGravity(Gravity.CENTER);
            t.setTypeface(Typeface.DEFAULT_BOLD);
            t.setPadding(dp(4), dp(10), dp(4), dp(10));
            t.setOnClickListener(v -> { mShowSel = false; open(page); });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1);
            if (i > 0) lp.leftMargin = dp(8);
            tabs.addView(t, lp);
            mTabs[i] = t;
        }
        panel.addView(tabs);

        mList = new LinearLayout(getContext());
        mList.setOrientation(LinearLayout.VERTICAL);
        mScroll = new ScrollView(getContext());
        mScroll.setFocusable(false);            /* the dialog's own keys move the selection, not Android's focus */
        mScroll.setDescendantFocusability(ViewGroup.FOCUS_BLOCK_DESCENDANTS);
        mScroll.setScrollbarFadingEnabled(false);
        mScroll.addView(mList);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1);
        slp.topMargin = dp(10);
        panel.addView(mScroll, slp);
        for (Row r : mRows) build(r);

        mHelp = text(13, C_HELP);
        mHelp.setSingleLine(false);
        mHelp.setMaxLines(3);
        mHelp.setMinLines(2);
        mHelp.setPadding(dp(6), dp(8), dp(6), dp(8));
        panel.addView(mHelp);

        LinearLayout foot = new LinearLayout(getContext());
        mResume = button(foot, "Resume", 2);
        mQuit = button(foot, "Quit game", 1);
        mResume.setOnClickListener(v -> dismiss());
        mQuit.setOnClickListener(v -> { mPackAsk = false; mSel = shown().size() + 1; quit(); refresh(); });
        panel.addView(foot);

        setContentView(panel);
        android.util.DisplayMetrics m = mAct.getResources().getDisplayMetrics();
        w.setLayout((int) Math.min(dp(600), m.widthPixels * 0.92f), (int) Math.min(dp(500), m.heightPixels * 0.95f));
        mShowSel = padConnected();
        open(sPage);
        mSel = shown().size();                  /* Resume */
        final Runnable tick = new Runnable() {  /* the pack's progress, while the menu is open */
            @Override public void run() {
                if (!isShowing()) return;
                refresh();
                mHelp.postDelayed(this, 500);
            }
        };
        mHelp.postDelayed(tick, 500);
        refresh();
    }

    private TextView button(LinearLayout in, String label, int weight) {
        TextView t = text(16, C_TITLE);
        t.setText(tr(label));
        t.setGravity(Gravity.CENTER);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(dp(8), dp(11), dp(8), dp(11));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, weight);
        if (in.getChildCount() > 0) lp.leftMargin = dp(10);
        in.addView(t, lp);
        return t;
    }

    /* one setting's line */
    private void build(final Row r) {
        LinearLayout l = new LinearLayout(getContext());
        l.setGravity(Gravity.CENTER_VERTICAL);
        l.setPadding(dp(12), 0, dp(8), 0);
        l.setMinimumHeight(dp(46));
        r.line = l;
        r.name = text(16, C_TEXT);
        r.name.setText(tr(r.label));
        r.name.setEllipsize(android.text.TextUtils.TruncateAt.END);
        l.addView(r.name, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, isSlider(r) ? 9 : 10));
        if (isSwitch(r)) {
            r.toggle = new Toggle(getContext());
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(46), dp(25));
            lp.rightMargin = dp(8);
            l.addView(r.toggle, lp);
            l.setOnClickListener(v -> { chosen(r); set(r, r.value != 0 ? 0 : 1); refresh(); });
        } else if (isSlider(r)) {
            r.bar = new SeekBar(getContext());
            r.bar.setMax((r.hi - r.lo) / r.step);
            r.bar.setFocusable(false);
            r.bar.setProgressTintList(ColorStateList.valueOf(C_EDGE));
            r.bar.setThumbTintList(ColorStateList.valueOf(C_TITLE));
            r.bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                @Override public void onProgressChanged(SeekBar sb, int p, boolean user) {
                    if (!user) return;
                    chosen(r);
                    set(r, r.lo + p * r.step);
                    refresh();
                }
                @Override public void onStartTrackingTouch(SeekBar sb) { }
                @Override public void onStopTrackingTouch(SeekBar sb) { }
            });
            l.addView(r.bar, new LinearLayout.LayoutParams(0, dp(40), 9));
            r.val = text(15, C_TITLE);
            r.val.setGravity(Gravity.END);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(54), ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.rightMargin = dp(8);
            l.addView(r.val, lp);
            l.setOnClickListener(v -> { chosen(r); refresh(); });
        } else {
            r.left = r.action ? null : arrow(l, "\u25C0", () -> { chosen(r); step(r, -1); refresh(); });
            r.val = text(15, C_TITLE);
            r.val.setGravity(r.action ? Gravity.END | Gravity.CENTER_VERTICAL : Gravity.CENTER);
            r.val.setEllipsize(android.text.TextUtils.TruncateAt.END);
            l.addView(r.val, r.action ? new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 10)
                                      : new LinearLayout.LayoutParams(dp(isPad(r) ? 190 : 130), ViewGroup.LayoutParams.WRAP_CONTENT));
            r.right = arrow(l, r.action ? "\u203A" : "\u25B6", r.action ? null : () -> { chosen(r); step(r, 1); refresh(); });
            l.setOnClickListener(v -> { chosen(r); choose(); if (isShowing()) refresh(); });
        }
    }

    private TextView arrow(LinearLayout in, String s, Runnable act) {
        TextView t = text(s.equals("\u203A") ? 22 : 14, C_EDGE);
        t.setText(s);
        t.setGravity(Gravity.CENTER);
        in.addView(t, new LinearLayout.LayoutParams(dp(act == null ? 26 : 44), dp(44)));
        if (act != null) t.setOnClickListener(v -> act.run());
        return t;
    }

    @Override
    protected void onStart() {
        super.onStart();
        MainActivity.nativeMenuShown(true);
    }

    @Override
    protected void onStop() {
        super.onStop();
        MainActivity.nativeMenuShown(false);
    }

    private int value(String key) {
        for (Row r : mRows) if (r.key.equals(key)) return r.value;
        return 0;
    }

    /* the open page's rows: the touch settings only while the touch controls are on */
    private ArrayList<Row> shown() {
        ArrayList<Row> s = new ArrayList<>();
        boolean touch = value("touch_controls") != 0;
        for (Row r : mRows)
            if (r.page == sPage && (touch || !r.key.startsWith("touch_") || r.key.equals("touch_controls"))) s.add(r);
        return s;
    }

    private void open(int page) {
        sPage = Math.max(0, Math.min(page, pages() - 1));
        mSel = 0;
        mQuitAsk = mPackAsk = false;
        refresh();
        mScroll.scrollTo(0, 0);
        mScroll.post(() -> mScroll.scrollTo(0, 0));     /* again once the new rows are laid out */
    }

    private void chosen(Row r) {
        int i = shown().indexOf(r);
        if (i != mSel) mPackAsk = false;
        mQuitAsk = false;
        mShowSel = true;
        if (i >= 0) mSel = i;
    }

    private void refresh() {
        ArrayList<Row> s = shown();
        if (mSel > s.size() + 1) mSel = s.size() + 1;
        for (int i = 0; i < mTabs.length; i++) paint(mTabs[i], i == sPage);
        boolean same = mList.getChildCount() == s.size();
        for (int i = 0; same && i < s.size(); i++) same = mList.getChildAt(i) == s.get(i).line;
        if (!same) {
            mList.removeAllViews();
            for (Row r : s) mList.addView(r.line);
        }
        for (int i = 0; i < s.size(); i++) {
            Row r = s.get(i);
            boolean sel = mShowSel && i == mSel;
            GradientDrawable g = new GradientDrawable();
            g.setColor(sel ? C_SEL_BG : Color.TRANSPARENT);
            g.setCornerRadius(dp(5));
            r.line.setBackground(g);
            r.name.setTextColor(sel ? C_SEL_TEXT : C_TEXT);
            if (r.toggle != null) r.toggle.set(r.value != 0);
            else if (r.bar != null) {
                r.bar.setProgress((r.value - r.lo) / r.step);
                r.val.setText(shortText(r));
            } else r.val.setText(r.action ? actionText(r) : valueText(r));
        }
        paint(mResume, mShowSel && mSel == s.size());
        paint(mQuit, mShowSel && mSel == s.size() + 1);
        mQuit.setText(tr(mQuitAsk ? "Tap again to quit" : "Quit game"));
        String h = mSel < s.size() ? s.get(mSel).help : mSel == s.size() ? "" :
                "Closes Halo 2. Campaign progress since the last checkpoint is lost.";
        if (!mShowSel) h = "";
        if (!h.isEmpty() && mSel < s.size() && s.get(mSel).key.equals("language")
                && (s.get(mSel).value > 0 || (voicePacks() & 1) == 0))
            h = (voicePacks() >> s.get(mSel).value & 1) != 0
                ? "Text and campaign voices: you have this language's voice pack. The game changes the next time it starts."
                : "Text only. The campaign's voices in this language need a voice pack: add one with Voice packs below.";
        if (mShowSel && mSel < s.size() && isPad(s.get(mSel)) && !s.get(mSel).key.equals("pad_sticks"))
            for (Row o : s)                     /* a button with two actions says so */
                if (o != s.get(mSel) && isPad(o) && !o.key.equals("pad_sticks") && o.value == s.get(mSel).value) {
                    h = String.format(tr("This button also does: %s."), tr(o.label));
                    break;
                }
        String keys = padConnected() ? tr("L1 / R1 page    A choose    B close") : "";
        mHelp.setText(h.isEmpty() ? keys : tr(h));
        if (mScrollTo && mSel < s.size()) {     /* keep the chosen row in view */
            final View line = s.get(mSel).line;
            mScroll.post(() -> {
                int top = line.getTop(), bottom = line.getBottom(), y = mScroll.getScrollY(), hh = mScroll.getHeight();
                if (top < y) mScroll.smoothScrollTo(0, top);
                else if (bottom > y + hh) mScroll.smoothScrollTo(0, bottom - hh);
            });
        }
        mScrollTo = false;
    }

    private static String shortText(Row r) { return r.key.equals("fov") ? r.value + "\u00B0" : valueText(r); }

    static final String[] LANG_NAMES = { "English", "日本語", "Deutsch", "Français", "Español", "Italiano", "한국어", "繁體中文" };

    private static int voicePacks() {
        try { return MainActivity.nativeVoicePacks(); } catch (Throwable t) { return 0; }
    }

    private String actionText(Row r) {
        if (r.key.equals("voice_pack")) {
            StringBuilder b = new StringBuilder();
            int have = voicePacks();
            for (int i = have > 1 ? 0 : 8; i < 8; i++) if ((have >> i & 1) != 0) b.append(b.length() > 0 ? ", " : "").append(LANG_NAMES[i]);
            return b.length() > 0 ? b.toString() : tr("Add from disc");
        }
        if (r.key.equals("add_maps")) {
            int have = 0;
            try { have = MapsActivity.installed(MainActivity.nativeInstallDir()).size(); } catch (Throwable t) { }
            return have + " / " + MapsActivity.count();
        }
        if (r.key.equals("xbox_live"))
            return tr(new java.io.File(MainActivity.nativeInstallDir(), "data/Identity/titlekeys.bin").isFile() ? "Set up" : "Not set up");
        if (r.key.equals("texture_pack"))
            return mPackAsk ? tr("Tap again to stop") : TexturePackJob.status();
        if (r.key.equals("server_address")) {
            String a = "";
            try { a = MainActivity.nativeServerAddress(); } catch (Throwable t) { }
            return a == null || a.isEmpty() ? tr("Automatic") : a;
        }
        return "";
    }

    private void set(Row r, int v) {
        if (v == r.value) return;
        r.value = v;
        MainActivity.nativeSettingSet(r.key, v);
    }

    private void step(Row r, int dir) {
        if (r.action) return;
        int v = r.value + dir * r.step;
        if (isSlider(r)) v = Math.max(r.lo, Math.min(v, r.hi));
        if (v > r.hi) v = r.lo;                 /* wraps, so one button cycles a setting */
        if (v < r.lo) v = r.hi;
        if (r.key.equals("button_prompts")) {   /* the menu's order (linux_menu.c PROMPT_ORDER), not the numbers' */
            final int[] order = { 0, 1, 7, 2, 5, 3, 6, 4 };
            int at = 0;
            for (int k = 0; k < order.length; k++) if (order[k] == r.value) at = k;
            v = order[(at + dir + order.length) % order.length];
        }
        set(r, v);
    }

    private void change(int dir) {
        ArrayList<Row> s = shown();
        if (mSel < s.size()) step(s.get(mSel), dir);
        else mSel = dir > 0 ? s.size() + 1 : s.size();      /* Resume and Quit game are side by side */
    }

    private void quit() {
        mShowSel = true;
        if (!mQuitAsk) { mQuitAsk = true; return; }
        dismiss();
        MainActivity.nativeQuitGame();
    }

    private void choose() {
        ArrayList<Row> s = shown();
        if (mSel == s.size()) { dismiss(); return; }
        if (mSel > s.size()) { quit(); return; }
        Row r = s.get(mSel);
        if (!r.action) { if (!isSlider(r)) step(r, 1); return; }
        if (r.key.equals("server_address")) askServerAddress();
        else if (r.key.equals("touch_layout")) { dismiss(); mAct.openEditor(); }
        else if (r.key.equals("pad_reset")) {
            int i = 0;
            for (Row p : s) if (isPad(p)) set(p, PAD_DEFAULTS[i++]);
        } else if (r.key.equals("voice_pack")) { dismiss(); mAct.openVoices(); }
        else if (r.key.equals("add_maps")) { dismiss(); mAct.openMaps(); }
        else if (r.key.equals("report")) { dismiss(); mAct.openReport(); }
        else if (r.key.equals("xbox_live")) { dismiss(); mAct.openIdentity(); }
        else if (r.key.equals("texture_pack")) {
            if (TexturePackJob.state == TexturePackJob.RUNNING) {
                if (!mPackAsk) { mPackAsk = true; return; }
                mPackAsk = false;
                TexturePackJob.requestStop();
            } else if (!TexturePackJob.installed())
                TexturePackJob.start();
        }
    }

    /* the address typed on the on-screen keyboard: OK saves it, Automatic clears it */
    private void askServerAddress() {
        String cur = "";
        try { cur = MainActivity.nativeServerAddress(); } catch (Throwable t) { }
        android.app.AlertDialog.Builder b = MainActivity.dialog(getContext());
        final android.widget.EditText e = new android.widget.EditText(b.getContext());
        e.setText(cur);
        e.setSingleLine(true);
        e.setHint("100.64.0.1 or myserver");
        e.setInputType(android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_VARIATION_URI);
        b.setTitle(tr("Server address"))
                .setMessage(tr("A server's or friend's address over Tailscale (or another VPN), or its name. "
                        + "Several: separate them with commas."))
                .setView(e)
                .setPositiveButton("OK", (d, w) -> {
                    MainActivity.nativeServerAddressSet(e.getText().toString().trim());
                    refresh();
                })
                .setNeutralButton(tr("Automatic"), (d, w) -> { MainActivity.nativeServerAddressSet(""); refresh(); })
                .setNegativeButton(tr("Cancel"), null)
                .show();
    }

    private void move(int d) {
        int n = shown().size() + 2;
        if (mShowSel) mSel = (mSel + d + n) % n;
        /* Resume and Quit game are one line: up from either goes to the last row, down to the first */
        if (d > 0 && mSel == n - 1) mSel = 0;
        else if (d < 0 && mSel == n - 1) mSel = n - 2;
        mShowSel = true;
        mScrollTo = true;
        mQuitAsk = mPackAsk = false;
    }

    private static boolean padConnected() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d != null && !d.isVirtual() && fromPad(d.getSources())) return true;
        }
        return false;
    }

    private static boolean fromPad(int src) {
        return (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
               (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    /* The controller also goes on to SDL while the menu has the focus, so the game's controller state stays true:
     * the game reads a neutral pad until everything is let go (app_menu.c); a button let go here and never seen
     * by SDL would stay pressed for it. */
    static void toSdl(KeyEvent ev) {
        int dev = ev.getDeviceId();
        if (!fromPad(ev.getSource())) return;
        try {
            if (ev.getAction() == KeyEvent.ACTION_DOWN && ev.getRepeatCount() == 0)
                SDLControllerManager.onNativePadDown(dev, ev.getKeyCode());
            else if (ev.getAction() == KeyEvent.ACTION_UP)
                SDLControllerManager.onNativePadUp(dev, ev.getKeyCode());
        } catch (Throwable t) { /* not an SDL controller */ }
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent ev) {
        if (fromPad(ev.getSource())) {
            try { SDLControllerManager.handleJoystickMotionEvent(ev); } catch (Throwable t) { }
            /* the left stick or the D-pad hat moves through the menu, one step per push */
            float y = ev.getAxisValue(MotionEvent.AXIS_HAT_Y), x = ev.getAxisValue(MotionEvent.AXIS_HAT_X);
            if (Math.abs(y) < 0.5f && Math.abs(x) < 0.5f) {
                y = ev.getAxisValue(MotionEvent.AXIS_Y);
                x = ev.getAxisValue(MotionEvent.AXIS_X);
            }
            long now = android.os.SystemClock.uptimeMillis();
            if (Math.abs(y) < 0.5f && Math.abs(x) < 0.5f) { mStickAt = 0; return true; }
            if (mStickAt != 0 && now - mStickAt < 300) return true;
            mStickAt = now;
            if (Math.abs(y) >= Math.abs(x)) move(y > 0 ? 1 : -1);
            else change(x > 0 ? 1 : -1);
            refresh();
            return true;
        }
        return super.dispatchGenericMotionEvent(ev);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent ev) {
        toSdl(ev);
        if (ev.getAction() != KeyEvent.ACTION_DOWN) return true;
        switch (ev.getKeyCode()) {
        case KeyEvent.KEYCODE_DPAD_UP: move(-1); break;
        case KeyEvent.KEYCODE_DPAD_DOWN: move(1); break;
        case KeyEvent.KEYCODE_DPAD_LEFT: change(-1); break;
        case KeyEvent.KEYCODE_DPAD_RIGHT: change(1); break;
        case KeyEvent.KEYCODE_BUTTON_L1: case KeyEvent.KEYCODE_PAGE_UP:
            open((sPage + pages() - 1) % pages());
            break;
        case KeyEvent.KEYCODE_BUTTON_R1: case KeyEvent.KEYCODE_PAGE_DOWN: case KeyEvent.KEYCODE_TAB:
            open((sPage + 1) % pages());
            break;
        case KeyEvent.KEYCODE_BUTTON_A: case KeyEvent.KEYCODE_DPAD_CENTER: case KeyEvent.KEYCODE_ENTER:
        case KeyEvent.KEYCODE_Z:                /* the keyboard's A (RECOMP_KEYBOARD, the toolkit's bindings) */
            if (ev.getRepeatCount() == 0) choose();
            break;
        case KeyEvent.KEYCODE_BUTTON_B: case KeyEvent.KEYCODE_BACK: case KeyEvent.KEYCODE_BUTTON_START:
        case KeyEvent.KEYCODE_ESCAPE: case KeyEvent.KEYCODE_X:
            if (ev.getRepeatCount() == 0) dismiss();
            return true;
        default:
            return true;
        }
        if (isShowing()) refresh();
        return true;
    }
}
