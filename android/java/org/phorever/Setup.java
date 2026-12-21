package org.phorever;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.system.Os;
import android.view.WindowManager;
import android.widget.TextView;
import java.io.*;
import java.util.*;
import java.util.zip.*;

/**
 * Builds the game from the player's disc image on first use, then starts it.
 * The app has no game code: Clang and Python come with it, and build_game.py
 * translates and compiles the game here. An update of the app only links again.
 */
public class Setup extends Activity {
    private static Thread worker;
    private static Setup current;               // the screen to show progress on
    private static String text = "";
    private TextView view;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        view = new TextView(this);
        view.setTextSize(16);
        view.setPadding(48, 48, 48, 48);
        setContentView(view);
    }

    @Override protected void onResume() {
        super.onResume();
        current = this;
        view.setText(text);
        if (worker == null || !worker.isAlive()) {
            worker = new Thread(this::work);
            worker.start();
        }
    }

    private static void show(String s) {
        text = s;
        Setup a = current;
        if (a != null) a.runOnUiThread(() -> a.view.setText(text));
    }

    private void work() {
        File files = getFilesDir(), data = getExternalFilesDir(null);
        try {
            String version = String.valueOf(new File(getPackageCodePath()).lastModified());
            File built = new File(files, "built");
            if (!version.equals(read(built))) {
                runOnUiThread(() -> getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON));
                show("Unpacking the tools...");
                unpackTools(files, data);
                if (!new File(files, "obj/done").exists() && !new File(data, "pso.iso").exists()) {
                    show("Copy your disc image to\n\n" + data + "/pso.iso\n\nand open the app again.");
                    return;
                }
                if (build(files, data) != 0) {
                    show(text + "\n\nThe game could not be built. The details are in\n" + data + "/setup.log");
                    return;
                }
                try (Writer w = new FileWriter(built)) { w.write(version); }
            }
            show("");
            runOnUiThread(() -> { startActivity(new Intent(this, Game.class)); finish(); });
        } catch (Exception e) {
            show("The game could not be built: " + e);
        }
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
