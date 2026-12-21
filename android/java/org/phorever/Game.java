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
}
