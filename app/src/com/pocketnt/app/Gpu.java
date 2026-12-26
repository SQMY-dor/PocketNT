package com.pocketnt.app;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.TimeUnit;

/**
 * Whether the phone's GPU can draw for Windows. A program of its own finds out (driver/gpu, --probe), since a driver
 * may crash or hang; the answer is kept until the app or Android changes, unless it was no. Without the GPU, Windows'
 * own software renderer draws what needs Direct3D, and everything else is as before.
 */
final class Gpu {
    /** For development: no phone's GPU, but this answer. */
    static String pretend;

    private static final int SECONDS = 10;
    private static String text;                 // what the program said, null until it was asked
    private static List<Runnable> waiting;      // while it is asked

    private Gpu() { }

    /** Runs this on the main thread once the answer is there, at once if it is already. Main thread. */
    static void ask(Context ctx, Runnable then) {
        if (text != null) {
            then.run();
            return;
        }
        SharedPreferences prefs = ctx.getSharedPreferences("app", Context.MODE_PRIVATE);
        if (pretend == null && version(ctx).equals(prefs.getString("gpu asked", null))) {
            text = prefs.getString("gpu", "");
            then.run();
            return;
        }
        if (waiting != null) {
            waiting.add(then);
            return;
        }
        waiting = new ArrayList<>();
        waiting.add(then);
        Context app = ctx.getApplicationContext();
        new Thread(() -> {
            String said = pretend != null ? pretend : probe(app);
            Log.i(Kernel.TAG, "gpu: " + said.replace('\n', ' '));
            new Handler(Looper.getMainLooper()).post(() -> {
                text = said;
                if (pretend == null && fits()) prefs.edit().putString("gpu asked", version(app)).putString("gpu", said).apply();
                List<Runnable> all = waiting;
                waiting = null;
                for (Runnable r : all) r.run();
            });
        }, "pocketnt-gpu").start();
    }

    /** What an answer is good for. Includes APK update timestamp so rebuilt APKs always re-probe. */
    private static String version(Context ctx) {
        long updated = 0;
        try {
            updated = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0).lastUpdateTime;
        } catch (PackageManager.NameNotFoundException ignored) {
        }
        return "v2 " + Updates.version(ctx) + " " + updated + " " + Build.FINGERPRINT;
    }

    static boolean fits() {
        return text != null && (text.equals("ok") || text.endsWith("\nok"));
    }

    /** Whether Windows has to do without it, because it does not fit or the user wants so. False until it is known. */
    static boolean unfit() {
        return text != null && (!fits() || off);
    }

    private static boolean off;  // as Windows was started

    /** Whether the user turned it off: a GPU can fit, and its driver still draw something wrong. */
    static boolean unwanted(Context ctx) {
        return ctx.getSharedPreferences("app", Context.MODE_PRIVATE).getBoolean("gpu off", false);
    }

    static void want(Context ctx, boolean on) {
        ctx.getSharedPreferences("app", Context.MODE_PRIVATE).edit().putBoolean("gpu off", !on).commit();
    }

    /** Before Windows starts: what the user wants counts from now on. */
    static void decide(Context ctx) {
        off = unwanted(ctx);
    }

    /** Everything it said. */
    static String text() {
        return text == null ? "not asked" : off ? text + "\nturned off by the user" : text;
    }

    private static String field(String prefix) {
        for (String line : text().split("\n"))
            if (line.startsWith(prefix)) return line.substring(prefix.length()).trim();
        return null;
    }

    /** Its name, or what there is instead. */
    static String name() {
        String n = field("gpu ");
        return n != null && !n.isEmpty() ? n : "?";
    }

    /** Hex PCI/Vulkan vendor ID, or null if unknown. */
    static String vendor() {
        String v = field("vendor ");
        return v != null && !v.isEmpty() ? v : null;
    }

    /** Hex PCI/Vulkan device ID, or null if unknown. */
    static String device() {
        String d = field("device ");
        return d != null && !d.isEmpty() ? d : null;
    }

    /** Whether probe succeeded only after falling back to uncached readback arenas. */
    static boolean uncached() {
        return "1".equals(field("uncached "));
    }

    private static Thread drain(InputStream stream, StringBuilder into, int limit, String name) {
        Thread t = new Thread(() -> {
            try (BufferedReader in = new BufferedReader(new InputStreamReader(stream))) {
                for (String line; (line = in.readLine()) != null; )
                    synchronized (into) {
                        if (into.length() < limit) into.append(line).append('\n');
                    }
            } catch (IOException ignored) {
                // it was ended
            }
        }, name);
        t.start();
        return t;
    }

    private static String probe(Context ctx) {
        StringBuilder out = new StringBuilder();
        StringBuilder err = new StringBuilder();
        Process p;
        try {
            p = new ProcessBuilder(new File(ctx.getApplicationInfo().nativeLibraryDir, "libpntgpu.so").getAbsolutePath(), "--probe")
                    .start();
        } catch (IOException e) {
            return "no " + e.getMessage();
        }
        Thread outReader = drain(p.getInputStream(), out, 8000, "pocketnt-gpu-out");
        Thread errReader = drain(p.getErrorStream(), err, 4000, "pocketnt-gpu-err");
        String end = null;
        try {
            if (!p.waitFor(SECONDS, TimeUnit.SECONDS)) {
                end = "no answer after " + SECONDS + " seconds";
                p.destroyForcibly();
            }
            outReader.join(1000);
            errReader.join(1000);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            end = "no interrupted";
            p.destroyForcibly();
        }
        String stdout, stderr;
        synchronized (out) { stdout = out.toString().trim(); }
        synchronized (err) { stderr = err.toString().trim(); }
        int code = -1;
        if (end == null) {
            code = p.exitValue();
            if (code > 128) end = "no it crashed, signal " + (code - 128);
            else if (code != 0 && !stdout.contains("no:") && !stdout.startsWith("no ")) end = "no exit " + code;
        }
        boolean hasOk = false;
        StringBuilder outClean = new StringBuilder();
        if (!stdout.isEmpty()) {
            for (String line : stdout.split("\n")) {
                if ("ok".equals(line.trim())) hasOk = true;
                else outClean.append(line).append('\n');
            }
        }
        String outText = outClean.toString();
        StringBuilder all = new StringBuilder();
        if (!stderr.isEmpty()) all.append(stderr).append('\n');
        if (!outText.isEmpty()) all.append(outText);
        if (end != null) all.append(end);
        else if (code == 0 && hasOk) all.append("ok");
        else if (!outText.contains("no:") && !outText.startsWith("no ")) all.append("no incomplete probe");
        return all.toString().trim();
    }
}
