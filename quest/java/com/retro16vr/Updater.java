package com.retro16vr;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInstaller;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;

import java.io.BufferedReader;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/**
 * Keeps the app up to date from its GitHub release.  The native side starts
 * each step and reads the static fields to show where things stand; nothing
 * here touches the native code.
 *
 * A sideloaded app cannot replace itself silently: the last step is always
 * the headset's own install dialog, where the player presses Install.
 */
public final class Updater {
    public static final int IDLE = 0;
    public static final int CHECKING = 1;
    public static final int UP_TO_DATE = 2;
    public static final int AVAILABLE = 3;
    public static final int DOWNLOADING = 4;
    public static final int WAITING_FOR_PLAYER = 5;   // the install dialog is up
    public static final int CHECK_FAILED = 6;
    public static final int INSTALL_FAILED = 7;
    public static final int NEEDS_PERMISSION = 8;     // sent to the settings page

    public static volatile int state = IDLE;
    public static volatile int latest = 0;
    public static volatile int progress = 0;          // percent, while downloading
    public static volatile String message = "";

    private static final String STATUS_ACTION = "com.retro16vr.INSTALL_STATUS";
    private static boolean receiverRegistered = false;

    private Updater() {}

    /** Reads the release's version number and compares it with ours. */
    public static void check(final String versionUrl, final int current) {
        if (state == CHECKING || state == DOWNLOADING) return;
        state = CHECKING;
        new Thread(new Runnable() {
            public void run() {
                try {
                    HttpURLConnection connection = open(versionUrl);
                    BufferedReader reader = new BufferedReader(
                            new InputStreamReader(connection.getInputStream(), "UTF-8"));
                    String line = reader.readLine();
                    reader.close();
                    connection.disconnect();
                    latest = Integer.parseInt(line.trim());
                    state = latest > current ? AVAILABLE : UP_TO_DATE;
                } catch (Exception e) {
                    message = String.valueOf(e.getMessage());
                    state = CHECK_FAILED;
                }
            }
        }, "update-check").start();
    }

    /** Downloads the APK straight into an install session and asks to install it. */
    public static void install(final Activity activity, final String apkUrl) {
        if (state == DOWNLOADING || state == WAITING_FOR_PLAYER) return;

        // Installing other packages needs the player's say-so, given once in
        // the system settings.
        if (Build.VERSION.SDK_INT >= 26 &&
                !activity.getPackageManager().canRequestPackageInstalls()) {
            state = NEEDS_PERMISSION;
            try {
                Intent intent = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                        Uri.parse("package:" + activity.getPackageName()));
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                activity.startActivity(intent);
            } catch (Exception e) {
                message = String.valueOf(e.getMessage());
                state = INSTALL_FAILED;
            }
            return;
        }

        state = DOWNLOADING;
        progress = 0;
        new Thread(new Runnable() {
            public void run() {
                PackageInstaller.Session session = null;
                try {
                    registerReceiver(activity);

                    PackageInstaller installer = activity.getPackageManager().getPackageInstaller();
                    PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(
                            PackageInstaller.SessionParams.MODE_FULL_INSTALL);
                    params.setAppPackageName(activity.getPackageName());
                    int id = installer.createSession(params);
                    session = installer.openSession(id);

                    HttpURLConnection connection = open(apkUrl);
                    long total = connection.getContentLength();
                    InputStream in = connection.getInputStream();
                    OutputStream out = session.openWrite("update.apk", 0, total > 0 ? total : -1);
                    byte[] buffer = new byte[65536];
                    long done = 0;
                    int read;
                    while ((read = in.read(buffer)) > 0) {
                        out.write(buffer, 0, read);
                        done += read;
                        if (total > 0) progress = (int) (done * 100 / total);
                    }
                    session.fsync(out);
                    out.close();
                    in.close();
                    connection.disconnect();

                    Intent status = new Intent(STATUS_ACTION);
                    status.setPackage(activity.getPackageName());
                    int flags = PendingIntent.FLAG_UPDATE_CURRENT;
                    if (Build.VERSION.SDK_INT >= 31) flags |= PendingIntent.FLAG_MUTABLE;
                    PendingIntent pending = PendingIntent.getBroadcast(activity, id, status, flags);
                    session.commit(pending.getIntentSender());
                    session.close();
                    session = null;
                    state = WAITING_FOR_PLAYER;
                } catch (Exception e) {
                    if (session != null) session.abandon();
                    message = String.valueOf(e.getMessage());
                    state = INSTALL_FAILED;
                }
            }
        }, "update-download").start();
    }

    /** The last resort: the download page in the headset's browser. */
    public static void openPage(Activity activity, String url) {
        try {
            Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            activity.startActivity(intent);
        } catch (Exception e) {
            message = String.valueOf(e.getMessage());
        }
    }

    // The installer reports back here: first to ask for the player's
    // confirmation, then with how it went.
    private static synchronized void registerReceiver(Activity activity) {
        if (receiverRegistered) return;
        BroadcastReceiver receiver = new BroadcastReceiver() {
            public void onReceive(Context context, Intent intent) {
                int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS,
                        PackageInstaller.STATUS_FAILURE);
                if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                    Intent confirm = (Intent) intent.getParcelableExtra(Intent.EXTRA_INTENT);
                    if (confirm != null) {
                        confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        context.startActivity(confirm);
                    }
                    state = WAITING_FOR_PLAYER;
                } else if (status == PackageInstaller.STATUS_SUCCESS) {
                    state = UP_TO_DATE;   // the app is replaced and restarted anyway
                } else {
                    String text = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
                    message = text != null ? text : ("status " + status);
                    state = status == PackageInstaller.STATUS_FAILURE_ABORTED ? AVAILABLE
                                                                           : INSTALL_FAILED;
                }
            }
        };
        activity.getApplicationContext().registerReceiver(receiver, new IntentFilter(STATUS_ACTION));
        receiverRegistered = true;
    }

    private static HttpURLConnection open(String address) throws Exception {
        // GitHub sends release downloads on to another host; follow by hand
        // so a change of host is never refused.
        for (int hop = 0; hop < 6; hop++) {
            HttpURLConnection connection = (HttpURLConnection) new URL(address).openConnection();
            connection.setConnectTimeout(10000);
            connection.setReadTimeout(20000);
            connection.setInstanceFollowRedirects(false);
            connection.setRequestProperty("User-Agent", "Retro16VR-updater");
            int code = connection.getResponseCode();
            if (code >= 300 && code < 400) {
                String next = connection.getHeaderField("Location");
                connection.disconnect();
                if (next == null) throw new Exception("redirect without a location");
                address = new URL(new URL(address), next).toString();
                continue;
            }
            if (code != 200) {
                connection.disconnect();
                throw new Exception("HTTP " + code);
            }
            return connection;
        }
        throw new Exception("too many redirects");
    }
}
