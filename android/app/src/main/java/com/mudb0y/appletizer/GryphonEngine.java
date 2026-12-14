package com.mudb0y.appletizer;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemClock;
import android.util.Log;

import com.st.SiriTtsService;

import java.io.File;
import java.io.IOException;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

/**
 * Runs Apple's Gryphon Siri voices via libsiritjni.so + libsiritts.so.
 *
 * Crash-hardening measures:
 * - Single dedicated worker thread + static lifecycle lock so nativeShutdown never races
 *   nativeSynth and only one Gryphon engine exists at a time.
 * - Persistent tripwire ("pendingProbe"): written synchronously before the first synthesis
 *   with active prompts enabled. If libsiritts aborts natively, the next open sees the
 *   tripwire and permanently demotes that voice to prompts OFF ("runtimeUnsafe").
 * - C++ exception guard detection: checks nativeVoiceDegraded() after every synthesis and
 *   permanently demotes voices that threw inside libsiritts.
 * - 12-second no-PCM stall watchdog: calls nativeStop() if libsiritts hangs.
 */
final class GryphonEngine implements SpeechEngine {
    private static final String TAG = "Appletizer";
    /** Matches Gryphon's output rate (48 kHz voice audio, 47999 avoids Android fast-track quirks). */
    private static final int OUTPUT_RATE = 47999;
    private static final int DEFAULT_VOLUME = 100;
    private static final long HANG_MS = 12_000L;

    private static final String PREFS = "gryphon_safety";
    private static final String KEY_PENDING = "prompt_probe_pending";
    private static final String KEY_UNSAFE = "prompt_unsafe_runtime";
    private static final String KEY_CONFIRMED = "prompt_confirmed_safe";

    private static final Object NATIVE_LOCK = new Object();
    private static final ExecutorService WORKER = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "gryphon-tts");
        t.setDaemon(true);
        return t;
    });

    private final Context app;
    private final String voiceKey;
    private final String language;
    private final boolean promptSafeActive;
    private final SiriTtsService bridge;
    private volatile long handle;
    private volatile boolean stopping;
    private volatile long lastProgressMs;
    private byte[] pcmBytes = new byte[4096];

    GryphonEngine(Context ctx, VoiceStore.Voice voice) throws IOException {
        this.app = ctx.getApplicationContext();
        this.voiceKey = voice.id();
        this.language = voice.language;

        File broker = new File(voice.dir, "broker.hdr");
        File adat = new File(voice.dir, "adat");
        if (!broker.isFile() || !adat.isFile() || adat.length() == 0) {
            throw new IOException("Gryphon voice data incomplete in " + voice.dir);
        }

        // Tripwire check: if a prior run crashed natively while probing prompts ON,
        // demote that voice permanently to prompts OFF.
        SharedPreferences prefs = safetyPrefs(app);
        String pending = prefs.getString(KEY_PENDING, null);
        if (voiceKey.equals(pending)) {
            Log.w(TAG, "gryphon tripwire triggered for " + voiceKey + "; disabling active prompts");
            markRuntimeUnsafe(app, voiceKey);
            prefs.edit().remove(KEY_PENDING).commit();
        }

        boolean wantPrompts = voice.gryphonPromptSafe && !isRuntimeUnsafe(app, voiceKey);
        this.promptSafeActive = wantPrompts;
        this.bridge = new SiriTtsService();

        String libPath = resolveSirittsLib(app);
        String routeLang = voice.gryphonRouteLang != null ? voice.gryphonRouteLang : "";
        String routeVoice = voice.gryphonRouteVoice != null ? voice.gryphonRouteVoice : "";

        long h = runNativeInit(voice.dir.getAbsolutePath(), libPath, routeLang, routeVoice, wantPrompts);
        if (h == 0) {
            // If injected Apple rules ever fail to load on a specific voice, fall back
            // to the voice's original broker.hdr and retry once.
            File orig = new File(voice.dir, "broker.hdr.orig");
            if (orig.isFile()) {
                try {
                    String origXml = VoiceStore.readFile(orig);
                    if (!origXml.equals(VoiceStore.readFile(broker))) {
                        Log.w(TAG, "gryphon nativeInit failed with Apple rules for " + voiceKey
                                + " (" + safeLastError() + "); retrying with original broker.hdr");
                        VoiceStore.writeStringAtomic(broker, origXml);
                        h = runNativeInit(voice.dir.getAbsolutePath(), libPath, routeLang, routeVoice, wantPrompts);
                    }
                } catch (IOException ignored) {
                }
            }
        }
        if (h == 0) {
            String err = safeLastError();
            throw new IOException("Gryphon nativeInit returned 0" + (err.isEmpty() ? "" : ": " + err));
        }
        this.handle = h;
    }

    private long runNativeInit(String dir, String libPath, String routeLang, String routeVoice,
                               boolean wantPrompts) throws IOException {
        Future<Long> f = WORKER.submit(() -> {
            synchronized (NATIVE_LOCK) {
                return bridge.nativeInit(dir, libPath, routeLang, routeVoice, wantPrompts);
            }
        });
        try {
            return f.get(15, TimeUnit.SECONDS);
        } catch (TimeoutException e) {
            throw new IOException("Gryphon nativeInit timed out for " + voiceKey);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("Gryphon nativeInit interrupted", e);
        } catch (ExecutionException e) {
            throw new IOException("Gryphon nativeInit failed", e.getCause());
        }
    }

    @Override
    public int sampleRate() {
        return OUTPUT_RATE;
    }

    @Override
    public int speak(String text, int rate, int pitch, Engine.Sink sink) {
        long h = handle;
        if (h == 0) return -1;

        String clean = GryphonEmojis.preprocess(app, language, text);
        if (clean.trim().isEmpty()) return 0;

        int effRate = clamp(rate <= 0 ? 100 : rate, 30, 400);
        int effPitch = (pitch <= 0 || pitch == 100) ? -1 : clamp(pitch, 50, 200);

        stopping = false;
        lastProgressMs = SystemClock.uptimeMillis();

        boolean armedProbe = promptSafeActive && !isConfirmedSafe(app, voiceKey);
        if (armedProbe) {
            // Synchronous commit so the flag survives an immediate native abort.
            safetyPrefs(app).edit().putString(KEY_PENDING, voiceKey).commit();
        }

        Future<Integer> future = WORKER.submit(() -> {
            synchronized (NATIVE_LOCK) {
                long cur = handle;
                if (cur == 0) return -1;
                if (stopping) return 0;
                bridge.setReceiver(pcm -> {
                    lastProgressMs = SystemClock.uptimeMillis();
                    if (stopping) return false;
                    int bytes = pcm.length * 2;
                    if (bytes > pcmBytes.length) pcmBytes = new byte[bytes];
                    for (int i = 0; i < pcm.length; i++) {
                        short s = pcm[i];
                        pcmBytes[i * 2] = (byte) (s & 0xFF);
                        pcmBytes[i * 2 + 1] = (byte) ((s >>> 8) & 0xFF);
                    }
                    return sink.audio(pcmBytes, bytes);
                });
                try {
                    int rc = bridge.nativeSynth(cur, clean, effRate, DEFAULT_VOLUME, effPitch);
                    if (armedProbe) {
                        confirmProbeSurvived(app, voiceKey);
                    }
                    if (bridge.nativeVoiceDegraded(cur) && !isRuntimeUnsafe(app, voiceKey)) {
                        Log.w(TAG, "gryphon voice degraded " + voiceKey + "; marking prompt-unsafe: " + safeLastError());
                        markRuntimeUnsafe(app, voiceKey);
                    }
                    return rc;
                } finally {
                    bridge.setReceiver(null);
                }
            }
        });

        try {
            while (true) {
                try {
                    int rc = future.get(1000, TimeUnit.MILLISECONDS);
                    if (stopping || rc >= 0) return 0;
                    Log.w(TAG, "gryphon nativeSynth failed rc=" + rc + ": " + safeLastError());
                    return rc;
                } catch (TimeoutException ignored) {
                    if (stopping) {
                        long cur = handle;
                        if (cur != 0) bridge.nativeStop(cur);
                    } else if (SystemClock.uptimeMillis() - lastProgressMs > HANG_MS) {
                        Log.w(TAG, "gryphon synthesis stalled for " + voiceKey + "; stopping");
                        stopping = true;
                        long cur = handle;
                        if (cur != 0) bridge.nativeStop(cur);
                        return -1;
                    }
                }
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            stop();
            return 0;
        } catch (ExecutionException e) {
            Log.w(TAG, "gryphon nativeSynth threw", e.getCause());
            return -1;
        }
    }

    @Override
    public void stop() {
        stopping = true;
        long h = handle;
        if (h != 0) {
            try {
                bridge.nativeStop(h);
            } catch (Throwable t) {
                Log.w(TAG, "gryphon nativeStop failed", t);
            }
        }
    }

    @Override
    public void close() {
        stopping = true;
        long h = handle;
        if (h == 0) return;
        try {
            bridge.nativeStop(h);
        } catch (Throwable ignored) {
        }
        Future<?> f = WORKER.submit(() -> {
            synchronized (NATIVE_LOCK) {
                long cur = handle;
                if (cur != 0) {
                    handle = 0;
                    bridge.setReceiver(null);
                    bridge.nativeShutdown(cur);
                }
            }
        });
        try {
            f.get(5, TimeUnit.SECONDS);
        } catch (Exception e) {
            Log.w(TAG, "gryphon close wait failed", e);
        }
    }

    private String safeLastError() {
        try {
            String s = bridge.nativeLastError();
            return s == null ? "" : s;
        } catch (Throwable t) {
            return "";
        }
    }

    private static String resolveSirittsLib(Context ctx) {
        String dir = ctx.getApplicationInfo().nativeLibraryDir;
        if (dir != null) {
            File f = new File(dir, "libsiritts.so");
            if (f.isFile()) return f.getAbsolutePath();
        }
        return "libsiritts.so";
    }

    private static int clamp(int v, int lo, int hi) {
        return v < lo ? lo : Math.min(v, hi);
    }

    private static SharedPreferences safetyPrefs(Context ctx) {
        return ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    private static boolean isRuntimeUnsafe(Context ctx, String key) {
        Set<String> s = safetyPrefs(ctx).getStringSet(KEY_UNSAFE, null);
        return s != null && s.contains(key);
    }

    private static boolean isConfirmedSafe(Context ctx, String key) {
        Set<String> s = safetyPrefs(ctx).getStringSet(KEY_CONFIRMED, null);
        return s != null && s.contains(key);
    }

    private static void markRuntimeUnsafe(Context ctx, String key) {
        SharedPreferences p = safetyPrefs(ctx);
        Set<String> unsafe = new HashSet<>(p.getStringSet(KEY_UNSAFE, new HashSet<>()));
        unsafe.add(key);
        Set<String> confirmed = new HashSet<>(p.getStringSet(KEY_CONFIRMED, new HashSet<>()));
        confirmed.remove(key);
        p.edit().putStringSet(KEY_UNSAFE, unsafe)
                .putStringSet(KEY_CONFIRMED, confirmed)
                .commit();
    }

    private static void confirmProbeSurvived(Context ctx, String key) {
        SharedPreferences p = safetyPrefs(ctx);
        Set<String> confirmed = new HashSet<>(p.getStringSet(KEY_CONFIRMED, new HashSet<>()));
        confirmed.add(key);
        SharedPreferences.Editor ed = p.edit().putStringSet(KEY_CONFIRMED, confirmed);
        if (key.equals(p.getString(KEY_PENDING, null))) ed.remove(KEY_PENDING);
        ed.apply();
    }

    /** Clears cached prompt-safety state when a Gryphon voice pack is deleted or reinstalled. */
    static void forgetSafety(Context ctx, String key) {
        AppletizerTtsService.forgetGryphonSafety(ctx, key);
    }

    static void forgetSafetyLocal(Context ctx, String key) {
        SharedPreferences p = safetyPrefs(ctx);
        Set<String> unsafe = new HashSet<>(p.getStringSet(KEY_UNSAFE, new HashSet<>()));
        Set<String> confirmed = new HashSet<>(p.getStringSet(KEY_CONFIRMED, new HashSet<>()));
        boolean changed = unsafe.remove(key) | confirmed.remove(key);
        SharedPreferences.Editor ed = p.edit();
        if (changed) {
            ed.putStringSet(KEY_UNSAFE, unsafe).putStringSet(KEY_CONFIRMED, confirmed);
        }
        if (key.equals(p.getString(KEY_PENDING, null))) {
            ed.remove(KEY_PENDING);
            changed = true;
        }
        if (changed) ed.apply();
    }
}
