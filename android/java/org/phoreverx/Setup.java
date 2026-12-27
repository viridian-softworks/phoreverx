package org.phoreverx;

import android.Manifest;
import android.app.Activity;
import android.app.NotificationManager;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;

/**
 * The first screen: starts the game when it is built, and otherwise shows how
 * SetupService is getting on building it from the player's disc image.
 */
public class Setup extends Activity {
    private static final int PICK = 1;
    private static Setup current;               // the screen to show progress on
    private TextView view;
    private Button pick;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);     // to watch the setup
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(48, 48, 48, 48);
        view = new TextView(this);
        view.setTextSize(16);
        pick = new Button(this);
        pick.setText("Choose the disc image");
        pick.setOnClickListener(v -> startActivityForResult(
            new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), PICK));
        box.addView(view);
        box.addView(pick);
        setContentView(box);
    }

    @Override protected void onResume() {
        super.onResume();
        current = this;
        if (SetupService.built(this)) {
            play();
            return;
        }
        update();
        if (!SetupService.running)
            build(null);
    }

    @Override protected void onPause() {
        super.onPause();
        current = null;
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        if (request == PICK && result == RESULT_OK && data != null && data.getData() != null)
            build(data.getData());
    }

    private void build(Uri iso) {
        if (Build.VERSION.SDK_INT >= 33 && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] { Manifest.permission.POST_NOTIFICATIONS }, 0);    // the progress, while away
        Intent s = new Intent(this, SetupService.class);
        if (iso != null)
            s.setData(iso).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startForegroundService(s);
    }

    /** SetupService has news. */
    static void update() {
        Setup a = current;
        if (a == null)
            return;
        a.runOnUiThread(() -> {
            if (SetupService.ready) {
                a.play();
                return;
            }
            a.view.setText(SetupService.text);
            a.pick.setVisibility(SetupService.needDisc ? View.VISIBLE : View.GONE);
        });
    }

    private void play() {
        if (isFinishing())
            return;
        getSystemService(NotificationManager.class).cancel(SetupService.NOTE);   // "ready": no longer news
        startActivity(new Intent(this, Game.class));
        finish();
    }
}
