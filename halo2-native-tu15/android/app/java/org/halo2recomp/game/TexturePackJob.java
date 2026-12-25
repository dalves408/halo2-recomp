package org.halo2recomp.game;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;
import java.util.Locale;

/* The hi-res texture pack installer (the PC's F1 menu / config.exe download, halo2_texture_download.exe --install):
 * downloads the official pack's parts from GitHub (the list the PC installers use, app_texpack.c), resumes a part
 * that was cut off, checks each part's pinned size and SHA-256, unpacks them (app_texpack.c: whole, 4x, on a device
 * that can show it, else each texture made smaller, 2x, as it is written), and moves the result into <install>/textures. Run from the settings
 * menu; one at a time; the downloaded parts are deleted once the pack is in place. */
final class TexturePackJob implements Runnable {
    static final int IDLE = 0, RUNNING = 1, DONE = 2, FAILED = 3, STOPPED = 4;
    static final int P_CHECK = 0, P_DOWNLOAD = 1, P_VERIFY = 2, P_UNPACK = 3, P_INSTALL = 4;
    static volatile int state = IDLE, phase;
    static volatile String error = "";
    static volatile long got, total, verifyDone, verifyTotal;
    static volatile double rate;            /* bytes per second */
    static volatile boolean stop;
    private static Thread sThread;

    private static String[] sParts;         /* "url sha bytes" */
    private static String sVersion = "";
    private static long sExtracted;

    private static void loadParts() {
        if (sParts != null) return;
        String[] lines = MainActivity.nativeTexPackParts().split("\n");
        String[] head = lines[0].split(" ");
        sVersion = head[0];
        sExtracted = Long.parseLong(head[1]);
        sParts = new String[lines.length - 1];
        System.arraycopy(lines, 1, sParts, 0, sParts.length);
    }

    static long downloadBytes() {
        loadParts();
        long n = 0;
        for (String p : sParts) n += Long.parseLong(p.split(" ")[2]);
        return n;
    }

    private static File dir() { return new File(MainActivity.nativeInstallDir()); }
    private static File marker() { return new File(dir(), "textures/.android_pack"); }

    /* the size the official pack, this revision, was put there at by this installer: 4 or 2; 0: it is not there. The
     * marker's text: the revision, and since 1.2.7 " 4x" when it is whole. */
    static int installedScale() {
        loadParts();
        try (FileInputStream in = new FileInputStream(marker())) {
            byte[] b = new byte[32];
            int n = in.read(b);
            String[] w = n > 0 ? new String(b, 0, n, "UTF-8").trim().split(" ") : new String[] { "" };
            return !w[0].equals(sVersion) ? 0 : w.length > 1 && w[1].equals("4x") ? 4 : 2;
        } catch (Exception e) {
            return 0;
        }
    }
    static int scale() {
        try { return MainActivity.nativeTexScale(); } catch (Throwable t) { return 2; }
    }
    /* nothing better to download for this device */
    static boolean installed() { return installedScale() >= scale(); }

    static String version() { loadParts(); return sVersion; }

    static synchronized void start() {
        if (state == RUNNING) return;
        stop = false;
        error = "";
        state = RUNNING;
        sThread = new Thread(new TexturePackJob(), "texture-pack");
        sThread.setPriority(Thread.MIN_PRIORITY);
        sThread.start();
    }

    static void requestStop() {
        stop = true;
        MainActivity.nativeTexStop();
    }

    /* one line for the menu */
    static String status() {
        int s = state;
        if (s == RUNNING) {
            switch (phase) {
            case P_DOWNLOAD:
                return String.format(Locale.US, "Downloading %d%%  (%.1f / %.1f GB%s)", total > 0 ? (int) (got * 100 / total) : 0,
                        got / 1e9, total / 1e9, rate > 0 ? String.format(Locale.US, ", %.1f MB/s", rate / 1e6) : "");
            case P_VERIFY:
                return String.format(Locale.US, "Checking %d%%", verifyTotal > 0 ? (int) (verifyDone * 100 / verifyTotal) : 0);
            case P_UNPACK: {
                long d = MainActivity.nativeTexUnpacked(false);
                return String.format(Locale.US, "Unpacking %d%%", sExtracted > 0 ? (int) Math.min(99, d * 100 / sExtracted) : 0);
            }
            case P_INSTALL: return "Installing";
            default: return "Starting";
            }
        }
        if (s == FAILED) return "Failed: " + error;
        if (s == STOPPED) return "Stopped: choose to resume";
        int have = installedScale();
        if (s == DONE || have >= scale()) return "Installed (" + version() + ", " + have + "x)";
        return String.format(Locale.US, have > 0 ? "Get the 4x textures (%.1f GB)" : "Download (%.1f GB)", downloadBytes() / 1e9);
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        f.delete();
    }

    private static String hex(byte[] b) {
        StringBuilder s = new StringBuilder();
        for (byte x : b) s.append(String.format("%02x", x & 255));
        return s.toString();
    }

    private static String sha256(File f) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        byte[] buf = new byte[1 << 20];
        try (InputStream in = new FileInputStream(f)) {
            int n;
            while ((n = in.read(buf)) > 0) {
                if (stop) throw new InterruptedException();
                md.update(buf, 0, n);
                verifyDone += n;
            }
        }
        return hex(md.digest());
    }

    private static final class Fail extends Exception {
        Fail(String m) { super(m); }
    }

    /* one part into cache/texture.bin, resuming texture.bin.part; base = the bytes of the parts before it */
    private static void download(String url, long bytes, File part, long base) throws Exception {
        long have = part.exists() ? part.length() : 0;
        if (have > bytes) { part.delete(); have = 0; }
        int tries = 0;
        while (have < bytes) {
            if (stop) throw new InterruptedException();
            HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
            c.setInstanceFollowRedirects(true);
            c.setConnectTimeout(15000);
            c.setReadTimeout(30000);
            c.setRequestProperty("User-Agent", "Halo2Recomp-Android/1.0");
            if (have > 0) c.setRequestProperty("Range", "bytes=" + have + "-");
            try {
                int code = c.getResponseCode();
                if (code == 200 && have > 0) have = 0;          /* the server sent it all again */
                else if (code != 200 && code != 206) throw new Fail("the server answered " + code);
                try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(part, have > 0)) {
                    byte[] buf = new byte[1 << 18];
                    long t0 = System.nanoTime(), b0 = have;
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        if (stop) throw new InterruptedException();
                        out.write(buf, 0, n);
                        have += n;
                        got = base + have;
                        double sec = (System.nanoTime() - t0) / 1e9;
                        if (sec > 1) rate = (have - b0) / sec;
                    }
                }
                tries = 0;
            } catch (InterruptedException | Fail e) {
                throw e;
            } catch (Exception e) {                                 /* a dropped connection: go on from where it got */
                if (++tries > 8) throw new Fail("the download keeps failing (" + e.getMessage() + ")");
                Thread.sleep(3000L * tries);
                have = part.length();
            } finally {
                c.disconnect();
            }
        }
    }

    @Override
    public void run() {
        File home = dir(), downloads = new File(home, "data/Downloads"), stage = new File(home, ".texture-stage");
        try {
            loadParts();
            phase = P_CHECK;
            total = downloadBytes();
            got = 0;
            final int size = scale();
            /* room for what is left to download and the unpacked pack, with some to spare */
            long need = size == 4 ? sExtracted + 700_000_000L : 2_500_000_000L;
            for (String p : sParts) {
                String[] f = p.split(" ");
                File cache = new File(downloads, f[1]);
                if (!new File(cache, "texture.bin").exists())
                    need += Long.parseLong(f[2]) - new File(cache, "texture.bin.part").length();
            }
            if (home.getUsableSpace() < need)
                throw new Fail(String.format(Locale.US, "needs about %.1f GB free (%.1f GB is free)", need / 1e9,
                        home.getUsableSpace() / 1e9));
            long base = 0;
            File[] done = new File[sParts.length];
            for (int i = 0; i < sParts.length; i++) {
                String[] f = sParts[i].split(" ");
                long bytes = Long.parseLong(f[2]);
                File cache = new File(downloads, f[1]);
                File part = new File(cache, "texture.bin.part"), complete = new File(cache, "texture.bin");
                cache.mkdirs();
                if (!(complete.exists() && complete.length() == bytes)) {
                    phase = P_DOWNLOAD;
                    download(f[0], bytes, part, base);
                    phase = P_VERIFY;
                    verifyDone = 0;
                    verifyTotal = bytes;
                    if (!sha256(part).equalsIgnoreCase(f[1])) {
                        part.delete();
                        throw new Fail("a downloaded part was damaged; choose to download it again");
                    }
                    if (!part.renameTo(complete)) throw new Fail("the download folder could not be written to");
                }
                done[i] = complete;
                base += bytes;
                got = base;
            }
            phase = P_UNPACK;
            deleteTree(stage);
            if (!stage.mkdirs()) throw new Fail("the game folder could not be written to");
            MainActivity.nativeTexUnpacked(true);
            for (File part : done) {
                if (stop) throw new InterruptedException();
                String err = MainActivity.nativeTexUnpack(part.getPath(), stage.getPath());
                if (err != null) {
                    deleteTree(stage);
                    if (stop) throw new InterruptedException();
                    throw new Fail(err);
                }
            }
            phase = P_INSTALL;
            File staged = new File(stage, "textures"), pack = new File(home, "textures");
            if (!staged.isDirectory()) throw new Fail("the unpacked pack has no textures folder");
            try (OutputStream m = new FileOutputStream(new File(staged, ".android_pack"))) {
                m.write((sVersion + (size == 4 ? " 4x" : "") + "\n").getBytes("UTF-8"));
            }
            File old = new File(home, "textures.previous");
            deleteTree(old);
            if (pack.exists() && !pack.renameTo(old)) throw new Fail("the old textures folder could not be moved");
            if (!staged.renameTo(pack)) {
                old.renameTo(pack);
                throw new Fail("the texture pack could not be moved into the game folder");
            }
            deleteTree(old);
            deleteTree(stage);
            deleteTree(new File(home, "textures.etc2"));    /* the game's compressed copies of the old pack */
            for (String p : sParts) deleteTree(new File(downloads, p.split(" ")[1]));
            MainActivity.nativeTexInstalled();
            state = DONE;
        } catch (InterruptedException e) {
            state = STOPPED;
        } catch (Fail e) {
            error = e.getMessage();
            state = FAILED;
        } catch (Exception e) {
            error = String.valueOf(e.getMessage());
            state = stop ? STOPPED : FAILED;
        }
    }
}
