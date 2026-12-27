package org.phoreverx;

import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.net.Uri;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import org.libsdl.app.SDLActivity;

/** The game: the library Setup compiled, with SDL inside it, in SDL's window. */
public class Game extends SDLActivity {
    private String library() { return new File(getFilesDir(), "libgame.so").getPath(); }

    @Override public void loadLibraries() { System.load(library()); }
    @Override protected String getMainSharedObject() { return library(); }
    @Override protected String getMainFunction() { return "phoreverx_main"; }        // host_android.c
    @Override protected String[] getArguments() { return new String[] { getExternalFilesDir(null).getPath() }; }

    private static native boolean saving();                                         // host_android.c
    private static native void keepCores();
    private static native void picked(int answer);                                   // 1: copied, 2: cancelled, 3: failed

    private static final int EXPORT = 1, IMPORT = 2;

    /** The Saves screen (frontend.cpp) wants a file: export.zip saved as name, or one chosen as import.zip. */
    public void pick(boolean load, String name) {
        Intent i = new Intent(load ? Intent.ACTION_OPEN_DOCUMENT : Intent.ACTION_CREATE_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE).setType(load ? "*/*" : "application/zip");
        if (!load) i.putExtra(Intent.EXTRA_TITLE, name);
        runOnUiThread(() -> {
            try { startActivityForResult(i, load ? IMPORT : EXPORT); }
            catch (ActivityNotFoundException e) { picked(3); }
        });
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != EXPORT && request != IMPORT) return;
        Uri uri = result == RESULT_OK && data != null ? data.getData() : null;
        if (uri == null) { picked(2); return; }
        File dir = getExternalFilesDir(null);
        new Thread(() -> {                                                          // a cloud app may take its time
            try (InputStream in = request == IMPORT ? getContentResolver().openInputStream(uri)
                                                    : new FileInputStream(new File(dir, "export.zip"));
                 OutputStream out = request == IMPORT ? new FileOutputStream(new File(dir, "import.zip"))
                                                      : getContentResolver().openOutputStream(uri, "wt")) {
                byte[] b = new byte[65536];
                long total = 0;
                for (int n; (n = in.read(b)) > 0; out.write(b, 0, n))
                    if ((total += n) > 100L << 20) throw new IOException("too large for a save");
            } catch (Exception e) {
                android.util.Log.e("PhoreverX", "save file", e);
                picked(3);
                return;
            }
            picked(1);                                                              // both are closed: all written
        }).start();
    }

    @Override protected void onPause() {
        if (!mBrokenLibraries) keepCores();                                         // while still in front
        super.onPause();
    }

    /** The game can't start twice in one process. */
    @Override protected void onDestroy() {
        super.onDestroy();
        android.os.Process.killProcess(android.os.Process.myPid());
    }

    /** Android may end the app at any time once this returns: a save in progress finishes first. */
    @Override protected void onStop() {
        super.onStop();
        for (int i = 0; i < 160 && !mBrokenLibraries && saving(); i++) {            // 8 s; Android waits 10
            try { Thread.sleep(50); } catch (InterruptedException e) { break; }
        }
    }
}
