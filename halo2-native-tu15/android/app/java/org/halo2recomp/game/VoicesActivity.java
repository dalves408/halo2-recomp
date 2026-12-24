package org.halo2recomp.game;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;

/* Voice packs (the menu's Game page): the player picks the image of their own Halo 2 disc of another region and
 * installer/halo2_voices.c (app_setup.c, libh2setup.so) copies its campaign voices into <install>/Voices/<Language>.
 * Runs in a process of its own (AndroidManifest.xml ":voices"); Cancel ends it, and the unfinished copy with it. The
 * result ("lang", h2_lang.h's index) goes back to MainActivity, which sets the language and offers the restart. Its texts
 * come translated from MainActivity (VOICE_TEXT). */
public class VoicesActivity extends Activity {
    static native int nativeRun(String installDir, int fd, String lang);
    static native String nativeProgress();

    private static final int PICK = 1;
    private static final String[] CODES = { "en", "ja", "de", "fr", "es", "it", "ko", "zh" };
    private static final String[] DIRS = { "English", "Japanese", "German", "French", "Spanish", "Italian", "Korean", "Chinese" };
    private static final int T_TITLE = 0, T_ABOUT = 1, T_CHOOSE = 2, T_CANCEL = 3, T_COPYING = 4, T_ASK = 5, T_ENGLISH = 6,
            T_NOT_HALO = 7, T_SPACE = 8, T_UNREADABLE = 9, T_NO_PICKER = 10;

    private String[] mText;
    private String mInstall;
    private Uri mDisc;
    private LinearLayout mChoices;
    private TextView mStatus, mError;
    private Button mChoose;
    private ProgressBar mBar;
    private volatile boolean mRunning;

    private int dp(float v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private TextView text(String s, float size, int color, boolean bold) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, size);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(0, dp(4), 0, dp(4));
        return t;
    }

    private Button button(String s, Runnable r) {
        Button b = new Button(this);
        b.setText(s);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        b.setTextColor(Color.WHITE);
        android.graphics.drawable.StateListDrawable bg = new android.graphics.drawable.StateListDrawable();
        for (int on = 1; on >= 0; on--) {       /* the focused button stands out for a controller */
            GradientDrawable g = new GradientDrawable();
            g.setColor(on != 0 ? 0xFF2F7AD0 : 0xFF1E5AA0);
            g.setCornerRadius(dp(6));
            g.setStroke(dp(2), on != 0 ? Color.WHITE : 0xFF5AA0E6);
            bg.addState(on != 0 ? new int[] { android.R.attr.state_focused } : new int[0], g);
        }
        b.setBackground(bg);
        b.setPadding(dp(18), dp(10), dp(18), dp(10));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(6);
        lp.rightMargin = dp(10);
        b.setLayoutParams(lp);
        b.setOnClickListener(v -> r.run());
        return b;
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        mText = getIntent().getStringArrayExtra("text");
        mInstall = getIntent().getStringExtra("install");
        if (mText == null || mText.length <= T_NO_PICKER || mInstall == null || mInstall.isEmpty()) { finish(); return; }
        System.loadLibrary("h2setup");
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(28), dp(20), dp(28), dp(20));
        col.addView(text(mText[T_TITLE], 26, Color.WHITE, true));
        col.addView(text(mText[T_ABOUT], 15, 0xFFC8D2E0, false));
        LinearLayout row = new LinearLayout(this);
        mChoose = button(mText[T_CHOOSE], this::pick);
        row.addView(mChoose);
        row.addView(button(mText[T_CANCEL], this::cancel));
        col.addView(row);
        mBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        mBar.setMax(1000);
        mBar.setVisibility(View.GONE);
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(18));
        blp.topMargin = dp(12);
        col.addView(mBar, blp);
        mStatus = text("", 15, Color.WHITE, false);
        col.addView(mStatus);
        mError = text("", 15, 0xFFFF6E64, true);
        col.addView(mError);
        mChoices = new LinearLayout(this);
        col.addView(mChoices);
        android.widget.HorizontalScrollView hs = new android.widget.HorizontalScrollView(this);
        col.removeView(mChoices);
        hs.addView(mChoices);
        col.addView(hs);
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(0xFF0A1428);
        sv.setFillViewport(true);
        sv.addView(col);
        setContentView(sv);
        mChoose.requestFocus();
    }

    private void pick() {
        if (mRunning) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");                       /* .iso has no reliable MIME type */
        try { startActivityForResult(i, PICK); }
        catch (Exception e) { mError.setText(mText[T_NO_PICKER]); }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req != PICK || res != RESULT_OK || data == null || data.getData() == null) return;
        mDisc = data.getData();
        run("");
    }

    private void run(final String lang) {
        if (mRunning || mDisc == null) return;
        mRunning = true;
        mError.setText("");
        mChoices.removeAllViews();
        mChoose.setEnabled(false);
        mChoose.setAlpha(0.4f);
        mBar.setProgress(0);
        mBar.setVisibility(View.VISIBLE);
        mStatus.setText(mText[T_COPYING]);
        new Thread(() -> {
            int r;
            try (ParcelFileDescriptor f = getContentResolver().openFileDescriptor(mDisc, "r")) {
                r = nativeRun(mInstall, f.getFd(), lang);
            } catch (Exception e) {
                r = 2;
            }
            final int code = r;
            runOnUiThread(() -> finished(code));
        }, "h2voices").start();
        mBar.postDelayed(new Runnable() {
            @Override public void run() {
                if (!mRunning) return;
                String[] p = nativeProgress().split("\n", -1);
                try {
                    int m = Integer.parseInt(p[0]);
                    mBar.setProgress(m);
                    int l = index(p.length > 1 ? p[1] : "");
                    mStatus.setText(mText[T_COPYING] + "  " + (l >= 0 ? SettingsMenu.LANG_NAMES[l] + "  " : "") + m / 10 + "%");
                } catch (Exception e) { }
                mBar.postDelayed(this, 250);
            }
        }, 250);
    }

    private static int index(String code) {
        for (int i = 0; i < CODES.length; i++) if (CODES[i].equals(code)) return i;
        return -1;
    }

    private void finished(int code) {
        mRunning = false;
        String[] p = nativeProgress().split("\n", -1);
        if (code == 0) {
            setResult(RESULT_OK, new Intent().putExtra("lang", index(p.length > 1 ? p[1] : "")));
            finish();
            return;
        }
        mBar.setVisibility(View.GONE);
        mStatus.setText("");
        mChoose.setEnabled(true);
        mChoose.setAlpha(1f);
        if (code == 7) {                        /* another region's disc: the player says which language it speaks */
            mStatus.setText(mText[T_ASK]);
            for (int i = 1; i < CODES.length; i++) {
                final String c = CODES[i];
                Button b = button(SettingsMenu.LANG_NAMES[i], () -> run(c));
                mChoices.addView(b);
                if (i == 1) b.requestFocus();
            }
            return;
        }
        mError.setText(mText[code == 8 ? T_ENGLISH : code == 3 || code == 4 ? T_NOT_HALO : code == 6 ? T_SPACE : T_UNREADABLE]);
        mChoose.requestFocus();
    }

    /* the unfinished copy goes too: its folder has the .part name until it is whole */
    private void cancel() {
        final boolean running = mRunning;
        setResult(RESULT_CANCELED);
        finish();
        if (!running) return;
        for (String d : DIRS) {
            File[] f = new File(mInstall, "Voices/" + d + ".part").listFiles();
            for (int i = 0; f != null && i < f.length; i++) f[i].delete();
            new File(mInstall, "Voices/" + d + ".part").delete();
        }
        mBar.postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 300);
    }

    @Override
    public void onBackPressed() { if (!mRunning) super.onBackPressed(); }     /* Cancel stops a copy */
}
