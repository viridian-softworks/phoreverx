package org.phoreverx;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.net.Uri;
import android.os.IBinder;
import android.os.PowerManager;
import android.system.Os;
import java.io.*;
import java.util.*;
import java.util.zip.*;

/**
 * Builds the game from the player's disc image: Clang and Python come with the
 * app, and build_game.py translates and compiles the game here. A foreground
 * service with a wake lock, so it goes on with the screen off or the app away.
 * build_game.py picks up where an interrupted build stopped; an update of the
 * app only links again.
 */
public class SetupService extends Service {
    static volatile String text = "";
    static volatile boolean running, ready, needDisc;
    static final int NOTE = 1;
    private long noted;                         // when the notification last changed

    /** The game is built, by this version of the app. */
    static boolean built(Context c) {
        return version(c).equals(read(new File(c.getFilesDir(), "built")));
    }

    private static String version(Context c) {
        return String.valueOf(new File(c.getPackageCodePath()).lastModified());
    }

    @Override public IBinder onBind(Intent i) { return null; }

    @Override public int onStartCommand(Intent intent, int flags, int id) {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel("setup", "Setup", NotificationManager.IMPORTANCE_LOW));
        startForeground(NOTE, note("Setting up the game", false), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        if (!running) {
            running = true;
            Uri iso = intent != null ? intent.getData() : null;
            new Thread(() -> work(iso)).start();
        }
        return START_NOT_STICKY;
    }

    private Notification note(String s, boolean done) {
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, Setup.class), PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, "setup").setSmallIcon(android.R.drawable.stat_sys_download)
            .setContentTitle(done ? "PhoreverX is ready" : "Setting up PhoreverX").setContentText(s)
            .setContentIntent(open).setOngoing(!done).setAutoCancel(done).setOnlyAlertOnce(true).build();
    }

    private void show(String s) {
        text = s;
        Setup.update();
        long now = System.currentTimeMillis();
        if (now - noted >= 1000) {
            noted = now;
            getSystemService(NotificationManager.class).notify(NOTE, note(s, false));
        }
    }

    private void work(Uri iso) {
        File files = getFilesDir(), data = getExternalFilesDir(null);
        PowerManager.WakeLock lock = getSystemService(PowerManager.class)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "phoreverx:setup");
        lock.acquire();
        boolean done = false;
        try {
            needDisc = false;
            String version = version(this);
            if (!version.equals(read(new File(files, "tools")))) {
                show("Unpacking the tools...");
                unpackTools(files, data);
                try (Writer w = new FileWriter(new File(files, "tools"))) { w.write(version); }
            }
            boolean unpacked = new File(files, "obj/done").exists() || stage(files, "disc");
            if (!unpacked && iso != null)
                copy(iso, new File(data, "pso.iso"));
            if (!unpacked && !new File(data, "pso.iso").exists()) {
                needDisc = true;
                show("PhoreverX builds the game from your own disc image: the US version of Phantasy Star Online "
                     + "Episode I & II for the Xbox. Choose the file, an .iso of about 2 GB, on this device. "
                     + "It takes about 20 minutes, and 6 GB of free space.");
                return;
            }
            if (build(files, data) != 0) {
                show(text + "\n\nThe game could not be built. The details are in\n" + data + "/setup.log");
                return;
            }
            try (Writer w = new FileWriter(new File(files, "built"))) { w.write(version); }
            done = ready = true;
            Setup.update();
        } catch (Exception e) {
            show("The game could not be built: " + e);
        } finally {
            lock.release();
            running = false;
            stopForeground(STOP_FOREGROUND_REMOVE);
            if (done)       // for a player who went away meanwhile
                getSystemService(NotificationManager.class).notify(NOTE, note("Tap to play", true));
            else if (!needDisc)
                getSystemService(NotificationManager.class).notify(NOTE, note(text, true));
            stopSelf();
        }
    }

    /** build_game.py's list of the stages it has finished. */
    private static boolean stage(File files, String name) {
        try (BufferedReader r = new BufferedReader(new FileReader(new File(files, "stages")))) {
            for (String l; (l = r.readLine()) != null; )
                if (l.equals(name))
                    return true;
        } catch (IOException e) {
        }
        return false;
    }

    /** The build tools can't read the picked file where it is: a copy, which build_game.py deletes once unpacked. */
    private void copy(Uri iso, File to) throws IOException {
        File part = new File(to.getPath() + ".part");
        long size = -1, done = 0;
        try (android.os.ParcelFileDescriptor p = getContentResolver().openFileDescriptor(iso, "r")) {
            if (p != null)
                size = p.getStatSize();
        }
        byte[] buf = new byte[1 << 20];
        try (InputStream in = getContentResolver().openInputStream(iso); OutputStream out = new FileOutputStream(part)) {
            for (int n; (n = in.read(buf)) > 0; ) {
                out.write(buf, 0, n);
                done += n;
                if (size > 0 && (done & ((64 << 20) - 1)) < n)
                    show("Copying the disc image... " + done * 100 / size + "%");
            }
        }
        if (!part.renameTo(to))
            throw new IOException("could not rename " + part);
    }

    private static String read(File f) {
        try (BufferedReader r = new BufferedReader(new FileReader(f))) { return r.readLine(); }
        catch (IOException e) { return null; }
    }

    private void unpackTools(File files, File data) throws Exception {
        Process rm = new ProcessBuilder("/system/bin/sh", "-c",
            "chmod -R u+w t link bin sysroot rt; rm -rf t link bin sysroot rt").directory(files).start();
        rm.waitFor();
        byte[] buf = new byte[1 << 16];
        try (ZipInputStream z = new ZipInputStream(new BufferedInputStream(getAssets().open("tools.zip")))) {
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                // The screens go to the folder the game runs in.
                File o = new File(e.getName().startsWith("ui/") ? data : files, e.getName());
                o.getParentFile().mkdirs();
                try (OutputStream s = new FileOutputStream(o)) { for (int n; (n = z.read(buf)) > 0; ) s.write(buf, 0, n); }
            }
        }
        // Android only runs programs from the app's native library folder, and only unpacks lib*.so to it:
        // these links give the tools the names they look each other up by.
        new File(files, "link").mkdir();
        new File(files, "bin").mkdir();
        String lib = getApplicationInfo().nativeLibraryDir;
        try (BufferedReader r = new BufferedReader(new FileReader(new File(files, "links.txt")))) {
            for (String l; (l = r.readLine()) != null; ) {
                String[] w = l.split(" ");
                Os.symlink(lib + "/" + w[1], files + "/" + w[0]);
            }
        }
    }

    /** build_game.py prints a line for each stage; everything else goes to setup.log. */
    private int build(File files, File data) throws Exception {
        String lib = getApplicationInfo().nativeLibraryDir;
        ProcessBuilder p = new ProcessBuilder(files + "/bin/python3", "-u", files + "/build_game.py", data.getPath());
        Map<String, String> e = p.environment();
        e.put("LD_LIBRARY_PATH", files + "/link:" + lib);
        e.put("LIBCAPSTONE_PATH", lib);
        e.put("PYTHONHOME", files + "/t");
        e.put("PYTHONUTF8", "1");
        e.put("TMPDIR", getCacheDir().getPath());
        e.put("HOME", files.getPath());
        Process q = p.directory(files).redirectError(new File(data, "setup-errors.log")).start();
        try (BufferedReader r = new BufferedReader(new InputStreamReader(q.getInputStream()))) {
            for (String l; (l = r.readLine()) != null; ) show(l);
        }
        return q.waitFor();
    }
}
