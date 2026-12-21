package org.phorever;

import java.io.File;
import org.libsdl.app.SDLActivity;

/** The game: the library Setup compiled, with SDL inside it, in SDL's window. */
public class Game extends SDLActivity {
    private String library() { return new File(getFilesDir(), "libgame.so").getPath(); }

    @Override public void loadLibraries() { System.load(library()); }
    @Override protected String getMainSharedObject() { return library(); }
    @Override protected String getMainFunction() { return "phorever_main"; }        // host_android.c
    @Override protected String[] getArguments() { return new String[] { getExternalFilesDir(null).getPath() }; }

    private static native boolean saving();                                         // host_android.c
    private static native void keepCores();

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
