package org.halo2recomp.game;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.StatFs;
import android.provider.OpenableColumns;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

/* The app's launcher screen. With the game's files installed it opens the game (MainActivity) at once. Otherwise it is
 * the first-run setup: the player picks their Halo 2 disc image and, if they have it, the Halo 2 Multiplayer Map Pack
 * disc image, and the PC importers (app_setup.c, libh2setup.so) copy and check the game's files into the app's folder
 * (/sdcard/Android/data/<package>/files: game_files/, and the Map Pack's maps in data/). Title update 1.5 is made from
 * the disc's own files with the patches in the APK (assets/patches), as Setup does on Windows. */
public class SetupActivity extends Activity {
    static native int nativeRun(String toolDir, String installDir, int gameFd, int mappackFd);
    static native String nativeProgress();

    private static final int PICK_GAME = 1, PICK_MAPPACK = 2;
    private static final long NEED_BYTES = 5L << 30;    /* game_files (4.4 GB) + the Map Pack's maps, with room to spare */

    private Uri mGame, mMappack;
    private TextView mGameName, mMappackName, mStatus, mError;
    private Button mGameBtn, mMappackBtn, mInstall;
    private ProgressBar mBar;
    private volatile boolean mRunning;

    /* the game files already there: where app_android.c / MainActivity look */
    private boolean installed() {
        if (new File(getFilesDir(), "game_files/default.xbe").exists()) return true;
        File[] dirs = getExternalFilesDirs(null);
        for (int i = 0; dirs != null && i < dirs.length; i++)
            if (dirs[i] != null && new File(dirs[i], "game_files/default.xbe").exists()) return true;
        return false;
    }

    private void startGame() {
        Intent i = new Intent(this, MainActivity.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(i);
        finish();
    }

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

    private Button button(String s) {
        Button b = new Button(this);
        b.setText(s);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        b.setTextColor(Color.WHITE);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xFF1E5AA0);
        bg.setCornerRadius(dp(6));
        bg.setStroke(dp(2), 0xFF5AA0E6);
        b.setBackground(bg);
        b.setPadding(dp(18), dp(10), dp(18), dp(10));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(6);
        b.setLayoutParams(lp);
        return b;
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (installed()) { startGame(); return; }
        System.loadLibrary("h2setup");
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(28), dp(20), dp(28), dp(20));
        col.addView(text("Halo 2 setup", 26, Color.WHITE, true));
        col.addView(text("The game is installed from your own copy of Halo 2. Pick its disc image (.iso or .xiso); "
                + "the game's files are copied out of it and checked, and title update 1.5 is applied. If you have the "
                + "Halo 2 Multiplayer Map Pack disc image, pick it too for its maps. This needs about 5 GB of free "
                + "space and takes a few minutes.", 15, 0xFFC8D2E0, false));

        col.addView(text("1. Halo 2 disc image (needed)", 17, 0xFF8CC8FF, true));
        mGameBtn = button("Choose the Halo 2 disc image");
        mGameBtn.setOnClickListener(v -> pick(PICK_GAME));
        col.addView(mGameBtn);
        mGameName = text("Nothing chosen yet", 14, 0xFFA0AAB4, false);
        col.addView(mGameName);

        col.addView(text("2. Map Pack disc image (optional)", 17, 0xFF8CC8FF, true));
        mMappackBtn = button("Choose the Map Pack disc image");
        mMappackBtn.setOnClickListener(v -> pick(PICK_MAPPACK));
        col.addView(mMappackBtn);
        mMappackName = text("Skipped: the game runs without it", 14, 0xFFA0AAB4, false);
        col.addView(mMappackName);

        mInstall = button("Install");
        mInstall.setEnabled(false);
        mInstall.setAlpha(0.4f);
        mInstall.setOnClickListener(v -> install());
        col.addView(mInstall);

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

        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(0xFF0A1428);
        sv.setFillViewport(true);
        sv.addView(col);
        setContentView(sv);
        mGameBtn.requestFocus();      /* a controller's d-pad moves between the buttons */
    }

    private void pick(int which) {
        if (mRunning) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");                       /* .iso has no reliable MIME type */
        try { startActivityForResult(i, which); }
        catch (Exception e) { mError.setText("This device has no file picker."); }
    }

    private String name(Uri u) {
        try (Cursor c = getContentResolver().query(u, new String[] { OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE },
                null, null, null)) {
            if (c != null && c.moveToFirst()) {
                String n = c.getString(0);
                long size = c.isNull(1) ? -1 : c.getLong(1);
                return size > 0 ? n + String.format("  (%.1f GB)", size / 1073741824.0) : n;
            }
        } catch (Exception e) { }
        return u.getLastPathSegment();
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (res != RESULT_OK || data == null || data.getData() == null) return;
        Uri u = data.getData();
        mError.setText("");
        if (req == PICK_GAME) {
            mGame = u;
            mGameName.setText(name(u));
            mGameName.setTextColor(Color.WHITE);
            mInstall.setEnabled(true);
            mInstall.setAlpha(1f);
            mInstall.requestFocus();
        } else if (req == PICK_MAPPACK) {
            mMappack = u;
            mMappackName.setText(name(u));
            mMappackName.setTextColor(Color.WHITE);
        }
    }

    /* the title update patches out of the APK, beside where the importer thinks it is (H2_TOOL_DIR) */
    private File unpackPatches() throws Exception {
        File tools = new File(getFilesDir(), "setup"), dir = new File(tools, "patches");
        dir.mkdirs();
        for (String n : getAssets().list("patches")) {
            try (InputStream in = getAssets().open("patches/" + n);
                 OutputStream out = new FileOutputStream(new File(dir, n))) {
                byte[] buf = new byte[1 << 16];
                int r;
                while ((r = in.read(buf)) > 0) out.write(buf, 0, r);
            }
        }
        return tools;
    }

    private void install() {
        if (mRunning || mGame == null) return;
        final File dest = getExternalFilesDir(null);
        if (dest == null) { mError.setText("No storage folder for the game files."); return; }
        long free = new StatFs(dest.getAbsolutePath()).getAvailableBytes();
        if (free < NEED_BYTES) {
            mError.setText(String.format("Not enough free space: %.1f GB free, about 5 GB needed.", free / 1073741824.0));
            return;
        }
        mRunning = true;
        mError.setText("");
        for (View v : new View[] { mGameBtn, mMappackBtn, mInstall }) { v.setEnabled(false); v.setAlpha(0.4f); }
        mBar.setVisibility(View.VISIBLE);
        mBar.setProgress(0);
        mStatus.setText("Starting");
        final Uri game = mGame, mappack = mMappack;
        new Thread(() -> {
            int r;
            String fail = null;
            ParcelFileDescriptor g = null, m = null;
            try {
                File tools = unpackPatches();
                g = getContentResolver().openFileDescriptor(game, "r");
                if (mappack != null) m = getContentResolver().openFileDescriptor(mappack, "r");
                r = nativeRun(tools.getAbsolutePath(), dest.getAbsolutePath(), g.getFd(), m != null ? m.getFd() : -1);
            } catch (Exception e) {
                r = 6;
                fail = "Setup could not start: " + e.getMessage();
            } finally {
                try { if (g != null) g.close(); } catch (Exception e) { }
                try { if (m != null) m.close(); } catch (Exception e) { }
            }
            final int code = r;
            final String why = fail;
            runOnUiThread(() -> finished(code, why));
        }, "h2setup").start();
        mBar.postDelayed(new Runnable() {
            @Override public void run() {
                if (!mRunning) return;
                String[] p = nativeProgress().split("\n", -1);
                try { mBar.setProgress(Integer.parseInt(p[0])); } catch (Exception e) { }
                if (p.length > 1 && !p[1].isEmpty()) mStatus.setText(p[1]);
                mBar.postDelayed(this, 250);
            }
        }, 250);
    }

    private void finished(int code, String why) {
        mRunning = false;
        if (code == 0) {
            mBar.setProgress(1000);
            mStatus.setText("Halo 2 is installed. Starting the game...");
            mBar.postDelayed(this::startGame, 1200);
            return;
        }
        String[] p = nativeProgress().split("\n", -1);
        String reason = why != null ? why : p.length > 2 && !p[2].isEmpty() ? p[2] : null;
        if (reason == null) {
            switch (code) {
                case 2: reason = "The disc image could not be opened."; break;
                case 3: reason = "That file is not an Xbox disc image. Pick your Halo 2 disc image (.iso or .xiso)."; break;
                case 4: reason = "That is not a supported Halo 2 disc (USA, Europe; Spain; Germany)."; break;
                case 5: reason = "The disc image is damaged or incomplete. Make a new dump of your disc."; break;
                case 6: reason = "The files could not be written. Check the free space."; break;
                case 7: reason = "Title update 1.5 could not be made from this disc's files."; break;
                case 8: reason = "That is not the Halo 2 Multiplayer Map Pack disc, or it could not be read."; break;
                case 9: reason = "The Map Pack disc image is damaged or incomplete."; break;
                default: reason = "Setup failed (code " + code + ")."; break;
            }
        }
        if (code == 8 || code == 9) {
            /* the game itself is installed: the Map Pack can be skipped */
            mStatus.setText("The game files are installed, but the Map Pack was not.");
            mError.setText(reason + " Pick another Map Pack image and Install again, or start without it.");
            mInstall.setText("Install the Map Pack");
            mMappack = null;
            mMappackName.setText("Skipped");
            Button go = button("Start without the Map Pack");
            go.setOnClickListener(v -> startGame());
            ((LinearLayout) mInstall.getParent()).addView(go, ((LinearLayout) mInstall.getParent()).indexOfChild(mInstall) + 1);
        } else {
            mStatus.setText("");
            mError.setText(reason);
        }
        mBar.setVisibility(View.GONE);
        for (View v : new View[] { mGameBtn, mMappackBtn, mInstall }) { v.setEnabled(true); v.setAlpha(1f); }
    }

    @Override
    public void onBackPressed() {
        if (!mRunning) super.onBackPressed();     /* not mid-copy */
    }
}
