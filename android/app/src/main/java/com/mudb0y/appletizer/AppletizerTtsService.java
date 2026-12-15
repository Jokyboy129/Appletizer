package com.mudb0y.appletizer;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioFormat;
import android.os.Build;
import android.os.Bundle;
import android.speech.tts.SynthesisCallback;
import android.speech.tts.SynthesisRequest;
import android.speech.tts.TextToSpeech;
import android.speech.tts.TextToSpeechService;
import android.speech.tts.Voice;
import android.util.Log;

import java.io.IOException;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

public class AppletizerTtsService extends TextToSpeechService {
    private static final String TAG = "Appletizer";
    /** Bundle extra to force an exact voice (e.g. when playing a sample). */
    static final String EXTRA_SAMPLE_VOICE = "com.mudb0y.appletizer.SAMPLE_VOICE";
    private static final String ACTION_EVICT_ALL = "com.mudb0y.appletizer.ACTION_EVICT_ALL";
    private static final String ACTION_EVICT_PACK = "com.mudb0y.appletizer.ACTION_EVICT_PACK";
    private static final String ACTION_FORGET_SAFETY = "com.mudb0y.appletizer.ACTION_FORGET_SAFETY";
    private static final String ACTION_RELOAD_PREFS = "com.mudb0y.appletizer.ACTION_RELOAD_PREFS";
    private static final String EXTRA_VOICE_IDS = "voice_ids";
    private static final String EXTRA_VOICE_KEY = "voice_key";
    /** Engines kept open, so switching between a few languages costs nothing. */
    private static final int CACHED_ENGINES = 3;

    private static volatile AppletizerTtsService active;
    private VoiceStore store;
    private final LinkedHashMap<String, SpeechEngine> engines = new LinkedHashMap<>(4, 0.75f, true);
    private volatile SpeechEngine speaking;
    private String[] currentLanguage = {"eng", "USA", ""};
    /** Voice IDs returned by onGetDefaultVoiceNameFor (for apps using system default). */
    private final Set<String> handedOutDefaults = ConcurrentHashMap.newKeySet();
    /** Voice IDs explicitly chosen by a client via TextToSpeech.setVoice() -> onLoadVoice(). */
    private final Set<String> explicitlyLoadedVoices = ConcurrentHashMap.newKeySet();

    private final BroadcastReceiver controlReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            String action = intent == null ? null : intent.getAction();
            if (ACTION_EVICT_ALL.equals(action)) {
                evictAllLocal();
            } else if (ACTION_EVICT_PACK.equals(action)) {
                String[] ids = intent.getStringArrayExtra(EXTRA_VOICE_IDS);
                if (ids != null) evictIdsLocal(ids);
            } else if (ACTION_FORGET_SAFETY.equals(action)) {
                String key = intent.getStringExtra(EXTRA_VOICE_KEY);
                if (key != null) GryphonEngine.forgetSafetyLocal(context, key);
            } else if (ACTION_RELOAD_PREFS.equals(action)) {
                if (store != null) store.forceReloadPrefs();
            }
        }
    };

    @Override
    public void onCreate() {
        store = VoiceStore.get(this);
        active = this;
        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_EVICT_ALL);
        filter.addAction(ACTION_EVICT_PACK);
        filter.addAction(ACTION_FORGET_SAFETY);
        filter.addAction(ACTION_RELOAD_PREFS);
        if (Build.VERSION.SDK_INT >= 33) {
            registerReceiver(controlReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            registerReceiver(controlReceiver, filter);
        }
        super.onCreate();
    }

    @Override
    public void onDestroy() {
        try {
            unregisterReceiver(controlReceiver);
        } catch (IllegalArgumentException ignored) {
        }
        if (active == this) active = null;
        synchronized (engines) {
            for (SpeechEngine e : engines.values()) e.close();
            engines.clear();
        }
        super.onDestroy();
    }

    /** Closes all idle cached engines (e.g. after toggling pronunciation dictionaries). */
    static void evictAll(Context ctx) {
        AppletizerTtsService svc = active;
        if (svc != null) {
            svc.evictAllLocal();
        }
        if (ctx != null) {
            Intent i = new Intent(ACTION_EVICT_ALL).setPackage(ctx.getPackageName());
            ctx.sendBroadcast(i);
        }
    }

    /** Closes any cached engine handles belonging to a pack that was just removed or updated. */
    static void evict(Context ctx, VoiceStore.Pack pack) {
        if (pack == null) return;
        String[] ids = new String[pack.names.length];
        for (int i = 0; i < pack.names.length; i++) {
            ids[i] = VoiceStore.Voice.voiceId(
                    pack.language, pack.names[i], pack.footprints[i], pack.gen);
        }
        AppletizerTtsService svc = active;
        if (svc != null) {
            svc.evictIdsLocal(ids);
        }
        if (ctx != null) {
            Intent i = new Intent(ACTION_EVICT_PACK)
                    .setPackage(ctx.getPackageName())
                    .putExtra(EXTRA_VOICE_IDS, ids);
            ctx.sendBroadcast(i);
        }
    }

    /** Resets cached Gryphon prompt-safety state inside the :tts process. */
    static void forgetGryphonSafety(Context ctx, String voiceKey) {
        if (ctx == null || voiceKey == null) return;
        if (active != null) {
            GryphonEngine.forgetSafetyLocal(ctx, voiceKey);
        }
        Intent i = new Intent(ACTION_FORGET_SAFETY)
                .setPackage(ctx.getPackageName())
                .putExtra(EXTRA_VOICE_KEY, voiceKey);
        ctx.sendBroadcast(i);
    }

    /** Notifies the :tts process to reload voice defaults / dictionary preferences. */
    static void notifyPrefsChanged(Context ctx) {
        if (ctx == null) return;
        Intent i = new Intent(ACTION_RELOAD_PREFS).setPackage(ctx.getPackageName());
        ctx.sendBroadcast(i);
    }

    private void evictAllLocal() {
        synchronized (engines) {
            Iterator<Map.Entry<String, SpeechEngine>> it = engines.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<String, SpeechEngine> entry = it.next();
                if (entry.getValue() == speaking) continue;
                entry.getValue().close();
                it.remove();
            }
        }
    }

    private void evictIdsLocal(String[] ids) {
        synchronized (engines) {
            Iterator<Map.Entry<String, SpeechEngine>> it = engines.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<String, SpeechEngine> entry = it.next();
                if (entry.getValue() == speaking) continue;
                for (String id : ids) {
                    if (id.equals(entry.getKey()) || (id + ":r").equals(entry.getKey())) {
                        entry.getValue().close();
                        it.remove();
                        break;
                    }
                }
            }
        }
    }

    @Override
    protected int onIsLanguageAvailable(String lang, String country, String variant) {
        Object[] m = store.match(lang, country);
        return m == null ? TextToSpeech.LANG_NOT_SUPPORTED : (Integer) m[1];
    }

    @Override
    protected String[] onGetLanguage() {
        return currentLanguage;
    }

    @Override
    protected int onLoadLanguage(String lang, String country, String variant) {
        Object[] m = store.match(lang, country);
        if (m == null) return TextToSpeech.LANG_NOT_SUPPORTED;
        currentLanguage = iso3Triple((String) m[0]);
        return (Integer) m[1];
    }

    @Override
    public List<Voice> onGetVoices() {
        List<Voice> out = new ArrayList<>();
        for (VoiceStore.Voice v : store.installed()) out.add(toAndroid(v));
        return out;
    }

    @Override
    public int onIsValidVoiceName(String name) {
        return store.find(name) != null ? TextToSpeech.SUCCESS : TextToSpeech.ERROR;
    }

    @Override
    public int onLoadVoice(String name) {
        VoiceStore.Voice v = store.find(name);
        if (v == null) return TextToSpeech.ERROR;
        explicitlyLoadedVoices.add(v.id());
        currentLanguage = iso3Triple(v.language);
        return TextToSpeech.SUCCESS;
    }

    @Override
    public String onGetDefaultVoiceNameFor(String lang, String country, String variant) {
        Object[] m = store.match(lang, country);
        VoiceStore.Voice v = m == null ? null : store.best((String) m[0]);
        if (v == null) return null;
        handedOutDefaults.add(v.id());
        return v.id();
    }

    @Override
    protected void onStop() {
        SpeechEngine e = speaking;
        if (e != null) e.stop();
    }

    @Override
    protected void onSynthesizeText(SynthesisRequest request, SynthesisCallback cb) {
        VoiceStore.Voice v = null;
        Bundle params = request.getParams();
        String explicit = params == null ? null : params.getString(EXTRA_SAMPLE_VOICE);
        if (explicit != null) {
            v = store.find(explicit);
        }
        if (v == null) {
            VoiceStore.Voice reqVoice = store.find(request.getVoiceName());
            if (reqVoice != null) {
                // Honor voices explicitly selected by external apps (e.g. SReader via setVoice).
                // Only redirect if the voice name was handed out by onGetDefaultVoiceNameFor
                // (not explicitly loaded via onLoadVoice) and the user has since changed
                // Appletizer's default voice for that language.
                VoiceStore.Voice curBest = store.best(reqVoice.language);
                boolean isStaleDefault = curBest != null
                        && !reqVoice.id().equals(curBest.id())
                        && handedOutDefaults.contains(reqVoice.id())
                        && !explicitlyLoadedVoices.contains(reqVoice.id());
                v = isStaleDefault ? curBest : reqVoice;
            } else {
                Object[] m = store.match(request.getLanguage(), request.getCountry());
                if (m != null) v = store.best((String) m[0]);
            }
        }
        if (v == null) {
            cb.error(TextToSpeech.ERROR_INVALID_REQUEST);
            return;
        }
        SpeechEngine e;
        try {
            e = engine(v);
        } catch (IOException ex) {
            Log.w(TAG, "opening " + v.id(), ex);
            cb.error(TextToSpeech.ERROR_SYNTHESIS);
            return;
        }

        String text = request.getCharSequenceText().toString();
        cb.start(e.sampleRate(), AudioFormat.ENCODING_PCM_16BIT, 1);
        speaking = e;
        int err;
        try {
            err = e.speak(text, request.getSpeechRate(), request.getPitch(), new Engine.Sink() {
                @Override
                public boolean audio(byte[] pcm, int length) {
                    int max = cb.getMaxBufferSize();
                    for (int off = 0; off < length; off += max)
                        if (cb.audioAvailable(pcm, off, Math.min(max, length - off)) != TextToSpeech.SUCCESS)
                            return false;
                    return true;
                }

                @Override
                public void word(int start, int end, int sample) {
                    cb.rangeStart(sample, start, end);
                }
            });
        } finally {
            speaking = null;
        }
        if (err != 0) {
            Log.w(TAG, String.format("synthesis failed: %#x", err));
            cb.error(TextToSpeech.ERROR_SYNTHESIS);
        } else {
            cb.done();
        }
    }

    private SpeechEngine engine(VoiceStore.Voice v) throws IOException {
        boolean useRules = v.gen == VoiceStore.VE2 || store.useAppleRules();
        String key = v.id() + (useRules ? ":r" : "");
        synchronized (engines) {
            SpeechEngine e = engines.get(key);
            if (e != null) return e;
            // libeci.so keeps process-global thread state, libsiritts.so keeps a
            // process-global gryphon path, and libneuralsiri.so holds ~70 MB of weights,
            // so close any idle engine of the same family before opening another.
            if (v.gen == VoiceStore.KONA || v.gen == VoiceStore.GRYPHON || v.gen == VoiceStore.NEURAL_SIRI) {
                String tagNeedle = "-" + v.gen.tag;
                Iterator<Map.Entry<String, SpeechEngine>> kit = engines.entrySet().iterator();
                while (kit.hasNext()) {
                    Map.Entry<String, SpeechEngine> entry = kit.next();
                    if (entry.getValue() == speaking) continue;
                    if (entry.getKey().contains(tagNeedle)) {
                        entry.getValue().close();
                        kit.remove();
                    }
                }
            }
            store.prepare(v);
            e = v.gen == VoiceStore.GRYPHON
                    ? new GryphonEngine(this, v)
                    : new Engine(v.engine(), v.dir, store.commonDir(v.gen), useRules);
            engines.put(key, e);
            Iterator<Map.Entry<String, SpeechEngine>> it = engines.entrySet().iterator();
            while (engines.size() > CACHED_ENGINES && it.hasNext()) {
                Map.Entry<String, SpeechEngine> old = it.next();
                if (old.getValue() == speaking) continue;
                old.getValue().close();
                it.remove();
            }
            return e;
        }
    }

    private static String[] iso3Triple(String code) {
        java.util.Locale l = java.util.Locale.forLanguageTag(code);
        return new String[] {VoiceStore.iso3Language(l.getLanguage()), VoiceStore.iso3Country(l.getCountry()), ""};
    }

    private static Voice toAndroid(VoiceStore.Voice v) {
        Set<String> features = new HashSet<>();
        int quality = ("premium".equals(v.footprint) || "siri".equals(v.footprint) || "neural".equals(v.footprint))
                ? Voice.QUALITY_VERY_HIGH
                : "enhanced".equals(v.footprint) ? Voice.QUALITY_HIGH
                : Voice.QUALITY_NORMAL;
        int latency = "compact".equals(v.footprint) ? Voice.LATENCY_LOW : Voice.LATENCY_NORMAL;
        return new Voice(v.id(), v.locale(), quality, latency, false, features);
    }
}
