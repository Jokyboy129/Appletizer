package com.mudb0y.appletizer;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.speech.tts.TextToSpeech;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeSet;

/** What voices exist, where they live on disk, and how Android locales map onto them. */
final class VoiceStore {

    /** One converted engine and the voices Apple made for it. */
    static final class Generation {
        final String id, library, tag;
        /** String resource naming the iOS versions it served. */
        final int era;

        Generation(String id, String library, String tag, int era) {
            this.id = id;
            this.library = library;
            this.tag = tag;
            this.era = era;
        }
    }

    static final Generation NEURAL_SIRI = new Generation("neuralsiri", "libneuralsiri.so", "siri-neural", R.string.era_neuralsiri);
    static final Generation GRYPHON = new Generation("gryphon", "libsiritts.so", "gryphon", R.string.era_gryphon);
    static final Generation VE2 = new Generation("ve2", "libve2.so", "ios16", R.string.era_ve2);
    static final Generation KONA = new Generation("kona", "libeci.so", "eloquence", R.string.era_kona);
    static final Generation MACINTALK = new Generation("macintalk", "libmacintalk.so", "macintalk", R.string.era_macintalk);
    static final Generation MACINTALK_PRO_ES = new Generation("macintalkpro_es", "liboutspoken.so", "macintalkpro-es", R.string.era_macintalkpro_es);
    static final Generation MACINTALK2 = new Generation("macintalk2", "liboutspoken.so", "macintalk2", R.string.era_macintalk2);
    static final Generation MACINTALK1 = new Generation("macintalk1", "liboutspoken.so", "macintalk1", R.string.era_macintalk1);
    static final Generation VE151 = new Generation("ve151", "libve151.so", "ios15", R.string.era_ve151);
    static final Generation MAC1011 = new Generation("mac1011", "libve151.so", "mac1011", R.string.era_mac1011);
    static final Generation VE131 = new Generation("ve131", "libve131.so", "ios7", R.string.era_ve131);
    /** The 32-bit iOS 3 to 6 engines, run inside an emulator by their bridge libraries. */
    static final Generation MAC109 = new Generation("mac109", "libve151.so", "mac109", R.string.era_mac109);
    static final Generation VAUTO = new Generation("vauto", "libvauto.so", "ios6", R.string.era_vauto);
    static final Generation MAC108 = new Generation("mac108", "libvauto.so", "mac108", R.string.era_mac108);
    static final Generation MAC107 = new Generation("mac107", "libvauto.so", "mac107", R.string.era_mac107);
    static final Generation VMOBILE = new Generation("vmobile", "libvmobile.so", "ios4", R.string.era_vmobile);
    /** Newest first, which is also the order voices are listed in. */
    static final List<Generation> GENERATIONS = Arrays.asList(
            NEURAL_SIRI, GRYPHON, VE2, KONA, MACINTALK, MACINTALK_PRO_ES, MACINTALK2, MACINTALK1,
            VE151, MAC1011, VE131, MAC109, VAUTO, MAC108, MAC107, VMOBILE);

    static boolean isStandaloneEngine(Generation g) {
        return g == KONA || g == MACINTALK || g == MACINTALK_PRO_ES || g == MACINTALK2 || g == MACINTALK1;
    }

    static boolean hideFootprint(Generation g) {
        return g == NEURAL_SIRI || g == GRYPHON || isStandaloneEngine(g);
    }

    static Generation generation(String id) {
        for (Generation g : GENERATIONS)
            if (g.id.equals(id)) return g;
        return null;
    }

    static final class Voice {
        final Generation gen;
        final String language;
        final String name;
        final String footprint;
        final File dir;
        /** Asset subfolder name when built in, or null for downloadable packs. */
        final String assetFolder;
        /** The download that brings this voice, or null when it is built in. */
        final Pack pack;
        /** Gryphon-only routing and prompt-safety metadata (null/false for other engines). */
        final String gryphonId;
        final String gryphonRouteLang;
        final String gryphonRouteVoice;
        final boolean gryphonPromptSafe;

        Voice(Generation gen, String language, String name, String footprint, File dir, String assetFolder, Pack pack) {
            this.gen = gen;
            this.language = language;
            this.name = name;
            this.footprint = footprint;
            this.dir = dir;
            this.assetFolder = assetFolder;
            this.pack = pack;
            this.gryphonId = pack != null ? pack.gryphonId : null;
            this.gryphonRouteLang = pack != null ? pack.routeLang : null;
            this.gryphonRouteVoice = pack != null ? pack.routeVoice : null;
            this.gryphonPromptSafe = pack != null && pack.promptSafe;
        }

        int qualityRank() {
            if ("premium".equals(footprint) || "siri".equals(footprint)) return 2;
            if ("enhanced".equals(footprint)) return 1;
            return 0;
        }

        String id() {
            return voiceId(language, name, footprint, gen);
        }

        static String voiceId(String language, String name, String footprint, Generation gen) {
            return language + "-" + name.toLowerCase(Locale.ROOT).replace(' ', '-')
                    + "-" + footprint + "-" + gen.tag;
        }

        Locale locale() {
            return Locale.forLanguageTag(language);
        }

        String engine() {
            return gen == MAC109 && "compact".equals(footprint) ? "libve131.so" : gen.library;
        }

        boolean installed() {
            if (pack == null) return true;
            if (!new File(dir, "broker.hdr").isFile()) return false;
            if (gen == GRYPHON) {
                File adat = new File(dir, "adat");
                return adat.isFile() && adat.length() > 0;
            }
            if (gen == NEURAL_SIRI) {
                File cfg = new File(dir, "gryphon.cfg");
                File nitro = new File(dir, "tacotron16/code.nitroir");
                File wrnn = new File(dir, "wavernn_h448_s0.0_fp32.sub2.gumbel.16.espresso.weights");
                return cfg.isFile() && nitro.isFile() && nitro.length() > 0
                        && wrnn.isFile() && wrnn.length() > 0;
            }
            return true;
        }

        /** The language's own name for itself, then the voice's name. */
        String sampleText() {
            Locale loc = locale();
            return loc.getDisplayName(loc) + ". " + name;
        }
    }

    /** One download from Apple: a single voice, or a compact and a premium one. */
    static final class Pack {
        final Generation gen;
        final String language, name, url, sha1;
        final long bytes, unpacked, zipBytes;
        final String[] folders, names, footprints;
        final String gryphonId, routeLang, routeVoice;
        final boolean promptSafe, deletePhrs;

        Pack(JSONObject o) throws JSONException {
            gen = generation(o.getString("engine"));
            language = o.getString("language");
            name = o.getString("name");
            url = o.getString("url");
            sha1 = o.getString("sha1");
            bytes = o.getLong("bytes");
            unpacked = o.getLong("unpacked");
            zipBytes = o.optLong("zipBytes", bytes);
            gryphonId = o.optString("gryphonId", null);
            routeLang = o.optString("routeLang", null);
            routeVoice = o.optString("routeVoice", null);
            promptSafe = o.optBoolean("promptSafe", false);
            deletePhrs = o.optBoolean("deletePhrs", false);
            JSONArray v = o.getJSONArray("voices");
            folders = new String[v.length()];
            names = new String[v.length()];
            footprints = new String[v.length()];
            for (int i = 0; i < v.length(); i++) {
                JSONObject x = v.getJSONObject(i);
                folders[i] = x.getString("folder");
                names[i] = x.getString("name");
                footprints[i] = x.getString("footprint");
            }
        }

        /** Single-voice packs can share a name across footprints, so the footprint is part of the key. */
        String key() {
            if (gen == GRYPHON && gryphonId != null && !gryphonId.isEmpty()) {
                return gen.id + "-" + language + "-" + gryphonId.toLowerCase(Locale.ROOT);
            }
            String k = gen.id + "-" + language + "-" + name.toLowerCase(Locale.ROOT).replace(' ', '-');
            return folders.length == 1 ? k + "-" + footprints[0] : k;
        }

        int megabytes() {
            return (int) Math.max(1, Math.round(bytes / 1e6));
        }
    }

    /** When only a language is asked for, the variant iOS itself would pick. */
    private static final Map<String, String> PREFERRED = new HashMap<>();

    /** Nuance 3-letter langcode to iOS 16 rules folder name, for generations without langietf. */
    private static final Map<String, String> LANGCODE_TO_RULES = new HashMap<>();

    static {
        PREFERRED.put("eng", "en-US");
        PREFERRED.put("spa", "es-ES");
        PREFERRED.put("fra", "fr-FR");
        PREFERRED.put("por", "pt-BR");
        PREFERRED.put("zho", "zh-CN");
        PREFERRED.put("nld", "nl-NL");
        String[][] codes = {
            {"ARW", "ar-001"}, {"CAH", "zh-HK"}, {"CZC", "cs-CZ"}, {"DAD", "da-DK"},
            {"DUB", "nl-BE"}, {"DUN", "nl-NL"}, {"ENA", "en-AU"}, {"ENE", "en-IE"},
            {"ENG", "en-GB"}, {"ENI", "en-IN"}, {"ENU", "en-US"}, {"ENZ", "en-ZA"},
            {"FIF", "fi-FI"}, {"FRC", "fr-CA"}, {"FRF", "fr-FR"}, {"GED", "de-DE"},
            {"GRG", "el-GR"}, {"HEI", "he-IL"}, {"HII", "hi-IN"}, {"HUH", "hu-HU"},
            {"IDI", "id-ID"}, {"ITI", "it-IT"}, {"JPJ", "ja-JP"}, {"KOK", "ko-KR"},
            {"MNC", "zh-CN"}, {"MNT", "zh-TW"}, {"NON", "nb-NO"}, {"PLP", "pl-PL"},
            {"PTB", "pt-BR"}, {"PTP", "pt-PT"}, {"ROR", "ro-RO"}, {"RUR", "ru-RU"},
            {"SKS", "sk-SK"}, {"SPE", "es-ES"}, {"SPM", "es-MX"}, {"SWS", "sv-SE"},
            {"THT", "th-TH"}, {"TRT", "tr-TR"},
        };
        for (String[] pair : codes) LANGCODE_TO_RULES.put(pair[0], pair[1]);
    }

    private static VoiceStore instance;

    static synchronized VoiceStore get(Context context) {
        if (instance == null) instance = new VoiceStore(context.getApplicationContext());
        return instance;
    }

    private static final class Builtin {
        final String folder, name;

        Builtin(String folder, String name) {
            this.folder = folder;
            this.name = name;
        }
    }

    private final Context app;
    private final File root;
    private final List<String> languages;
    /** generation id, then language, to built-in voices. */
    private final Map<String, Map<String, List<Builtin>>> builtin = new HashMap<>();
    private final List<Pack> packs = new ArrayList<>();
    private final SharedPreferences defaults;
    private final File prefsFile;
    private long prefsMtime = -1L;
    private final Map<String, String> defaultVoices = new HashMap<>();
    private boolean appleRulesEnabled = true;
    private final String build;

    private VoiceStore(Context app) {
        this.app = app;
        root = new File(app.getFilesDir(), "voices");
        defaults = app.getSharedPreferences("defaults", Context.MODE_PRIVATE);
        prefsFile = new File(root, "prefs.json");
        syncPrefsLocked();
        String b;
        try {
            b = Long.toString(app.getPackageManager().getPackageInfo(app.getPackageName(), 0).lastUpdateTime);
        } catch (PackageManager.NameNotFoundException e) {
            b = "0";
        }
        build = b;
        TreeSet<String> langs = new TreeSet<>();
        try {
            JSONArray a = new JSONObject(readAsset("catalog.json")).getJSONArray("packs");
            for (int i = 0; i < a.length(); i++) {
                Pack p = new Pack(a.getJSONObject(i));
                if (p.gen != null) packs.add(p);
            }
        } catch (IOException | JSONException e) {
            throw new IllegalStateException("APK assets are incomplete", e);
        }
        for (Generation g : GENERATIONS) {
            Map<String, List<Builtin>> byLang = new LinkedHashMap<>();
            builtin.put(g.id, byLang);
            String[] listed;
            try {
                listed = readAsset("voices/" + g.id + "/index.txt").split("\n");
            } catch (IOException e) {
                continue;
            }
            // The TTS service builds this store, so one broken language must not
            // take every other voice down with it.
            for (String line : listed) {
                String folder = line.trim();
                if (folder.isEmpty()) continue;
                try {
                    String xml = readAsset("voices/" + g.id + "/" + folder + "/broker.hdr");
                    String name = brokerTag(xml, "voice");
                    String lang;
                    if (isStandaloneEngine(g)) {
                        lang = brokerTag(xml, "langietf");
                    } else if (g == MAC107 || g == MAC108 || g == MAC109) {
                        lang = readAsset("voices/" + g.id + "/" + folder + "/locale").trim();
                    } else {
                        lang = folder;
                    }
                    if (lang.isEmpty()) lang = folder;
                    List<Builtin> list = byLang.get(lang);
                    if (list == null) {
                        list = new ArrayList<>();
                        byLang.put(lang, list);
                    }
                    list.add(new Builtin(folder, name));
                    langs.add(lang);
                } catch (IOException e) {
                    android.util.Log.w("Appletizer", "skipping " + g.id + " " + folder, e);
                }
            }
        }
        for (Pack p : packs) langs.add(p.language);
        languages = Collections.unmodifiableList(new ArrayList<>(langs));
        migrate();
    }

    /** 0.1 kept one compact and one iOS 7 premium voice per language elsewhere. */
    private void migrate() {
        File[] old = new File(root, "premium").listFiles();
        if (old != null) {
            for (File d : old) {
                Pack p = pack(VE131, d.getName());
                if (p != null && new File(d, "broker.hdr").isFile() && !packDir(p).exists()) {
                    //noinspection ResultOfMethodCallIgnored
                    packDir(p).getParentFile().mkdirs();
                    //noinspection ResultOfMethodCallIgnored
                    d.renameTo(packDir(p));
                }
            }
        }
        deleteTree(new File(root, "premium"));
        deleteTree(new File(root, "compact"));
    }

    List<String> languages() {
        return languages;
    }

    private Pack pack(Generation g, String language) {
        for (Pack p : packs)
            if (p.gen == g && p.language.equals(language)) return p;
        return null;
    }

    Pack pack(String key) {
        for (Pack p : packs)
            if (p.key().equals(key)) return p;
        return null;
    }

    File commonDir(Generation g) {
        return new File(root, (g == MAC1011 || g == NEURAL_SIRI ? VE151 : g).id + "/common");
    }

    File packDir(Pack p) {
        return new File(root, p.gen.id + "/packs/" + p.key().substring(p.gen.id.length() + 1));
    }

    boolean installed(Pack p) {
        for (String f : p.folders) {
            File d = new File(packDir(p), f);
            if (!new File(d, "broker.hdr").isFile()) return false;
            if (p.gen == GRYPHON) {
                File adat = new File(d, "adat");
                if (!adat.isFile() || adat.length() == 0) return false;
            } else if (p.gen == NEURAL_SIRI) {
                File cfg = new File(d, "gryphon.cfg");
                File nitro = new File(d, "tacotron16/code.nitroir");
                File wrnn = new File(d, "wavernn_h448_s0.0_fp32.sub2.gumbel.16.espresso.weights");
                if (!cfg.isFile() || !nitro.isFile() || nitro.length() == 0
                        || !wrnn.isFile() || wrnn.length() == 0) return false;
            }
        }
        return true;
    }

    /** Every voice of a language, installed or not, newest generation first. */
    List<Voice> voices(String language) {
        List<Voice> out = new ArrayList<>();
        for (Generation g : GENERATIONS) {
            List<Builtin> list = builtin.get(g.id).get(language);
            if (list != null) {
                for (Builtin b : list) {
                    out.add(new Voice(g, language, b.name, "compact",
                            new File(root, g.id + "/builtin/" + b.folder), b.folder, null));
                }
            }
            for (Pack p : packs) {
                if (p.gen != g || !p.language.equals(language)) continue;
                for (int i = 0; i < p.folders.length; i++)
                    out.add(new Voice(g, language, p.names[i], p.footprints[i],
                            new File(packDir(p), p.folders[i]), null, p));
            }
        }
        return out;
    }

    List<Voice> installed() {
        List<Voice> out = new ArrayList<>();
        for (String l : languages)
            for (Voice v : voices(l))
                if (v.installed()) out.add(v);
        return out;
    }

    Voice find(String id) {
        if (id == null) return null;
        for (Voice v : installed())
            if (v.id().equals(id)) return v;
        return null;
    }

    synchronized void setDefault(Voice v) {
        syncPrefsLocked();
        defaultVoices.put(v.language, v.id());
        savePrefsLocked();
        defaults.edit().putString(v.language, v.id()).apply();
        AppletizerTtsService.notifyPrefsChanged(app);
    }

    /**
     * The voice a language speaks with when no voice is named: the one chosen
     * in the app, else the newest installed premium voice, else the newest
     * built-in one.
     */
    Voice best(String language) {
        String chosenId;
        synchronized (this) {
            syncPrefsLocked();
            chosenId = defaultVoices.get(language);
        }
        Voice chosen = find(chosenId);
        if (chosen != null && chosen.language.equals(language)) return chosen;
        List<Voice> all = voices(language);
        for (int rank = 2; rank >= 0; rank--)
            for (Voice v : all)
                if (!isStandaloneEngine(v.gen) && v.qualityRank() == rank && v.installed()) return v;
        for (Voice v : all)
            if (v.installed()) return v;
        return null;
    }

    /**
     * The language code serving an ISO 639 / 3166 pair (either letter count),
     * with the TextToSpeech LANG_* level it reaches; null when unsupported.
     */
    Object[] match(String lang, String country) {
        String l = iso3Language(lang);
        String c = iso3Country(country);
        if (l.isEmpty()) return null;
        if (l.equals("yue")) {
            l = "zho";
            if (c.isEmpty()) c = "HKG";
        }
        String langOnly = null;
        for (String code : languages) {
            Locale loc = Locale.forLanguageTag(code);
            if (!iso3Language(loc.getLanguage()).equals(l)) continue;
            if (!c.isEmpty() && iso3Country(loc.getCountry()).equals(c))
                return new Object[] {code, TextToSpeech.LANG_COUNTRY_AVAILABLE};
            if (langOnly == null) langOnly = code;
        }
        if (langOnly == null) return null;
        String preferred = PREFERRED.get(l);
        return new Object[] {preferred != null ? preferred : langOnly, TextToSpeech.LANG_AVAILABLE};
    }

    static String iso3Language(String lang) {
        if (lang == null || lang.isEmpty()) return "";
        String l = lang.toLowerCase(Locale.ROOT);
        if (l.equals("nob") || l.equals("nno") || l.equals("nb") || l.equals("nn")) return "nor";
        try {
            return new Locale(l).getISO3Language();
        } catch (java.util.MissingResourceException e) {
            return l;
        }
    }

    static String iso3Country(String country) {
        if (country == null || country.isEmpty()) return "";
        try {
            return new Locale("", country).getISO3Country();
        } catch (java.util.MissingResourceException e) {
            return country.toUpperCase(Locale.ROOT);
        }
    }

    private static final String PREF_APPLE_RULES = "use_apple_rules";

    synchronized boolean useAppleRules() {
        syncPrefsLocked();
        return appleRulesEnabled;
    }

    void setUseAppleRules(boolean enabled) {
        synchronized (this) {
            syncPrefsLocked();
            appleRulesEnabled = enabled;
            savePrefsLocked();
        }
        defaults.edit().putBoolean(PREF_APPLE_RULES, enabled).apply();
        AppletizerTtsService.notifyPrefsChanged(app);
        AppletizerTtsService.evictAll(app);
    }

    synchronized void forceReloadPrefs() {
        prefsMtime = -1L;
        syncPrefsLocked();
    }

    /** Reloads cross-process preferences whenever prefs.json changes on disk. */
    private void syncPrefsLocked() {
        if (!prefsFile.isFile()) {
            if (prefsMtime >= 0) return;
            defaultVoices.clear();
            appleRulesEnabled = defaults.getBoolean(PREF_APPLE_RULES, true);
            for (Map.Entry<String, ?> e : defaults.getAll().entrySet()) {
                if (!PREF_APPLE_RULES.equals(e.getKey()) && e.getValue() instanceof String) {
                    defaultVoices.put(e.getKey(), (String) e.getValue());
                }
            }
            savePrefsLocked();
            return;
        }
        long mt = prefsFile.lastModified();
        if (mt == prefsMtime) return;
        try {
            JSONObject obj = new JSONObject(readFile(prefsFile));
            appleRulesEnabled = obj.optBoolean(PREF_APPLE_RULES, true);
            defaultVoices.clear();
            JSONObject defs = obj.optJSONObject("defaults");
            if (defs != null) {
                java.util.Iterator<String> it = defs.keys();
                while (it.hasNext()) {
                    String k = it.next();
                    String val = defs.optString(k, null);
                    if (val != null) defaultVoices.put(k, val);
                }
            }
            prefsMtime = mt;
        } catch (IOException | JSONException ignored) {
        }
    }

    private void savePrefsLocked() {
        try {
            if (!root.isDirectory()) {
                //noinspection ResultOfMethodCallIgnored
                root.mkdirs();
            }
            JSONObject obj = new JSONObject();
            obj.put(PREF_APPLE_RULES, appleRulesEnabled);
            JSONObject defs = new JSONObject();
            for (Map.Entry<String, String> e : defaultVoices.entrySet()) {
                defs.put(e.getKey(), e.getValue());
            }
            obj.put("defaults", defs);
            writeStringAtomic(prefsFile, obj.toString());
            prefsMtime = prefsFile.lastModified();
        } catch (IOException | JSONException ignored) {
        }
    }

    /** Puts a voice's files where the engine reads them; built-in ones come out of the APK once per install. */
    synchronized void prepare(Voice v) throws IOException {
        if (v.gen == GRYPHON) {
            prepareGryphon(v);
            return;
        }
        Generation cg = (v.gen == MAC1011 || v.gen == NEURAL_SIRI) ? VE151 : v.gen;
        String commonAsset = "voices/" + cg.id + "/common";
        String[] commonFiles = app.getAssets().list(commonAsset);
        if (commonFiles != null && commonFiles.length > 0)
            copyAssetDir(commonAsset, commonDir(v.gen));
        if (v.pack == null) copyAssetDir("voices/" + v.gen.id + "/" + v.assetFolder, v.dir);
        if (!isStandaloneEngine(v.gen) && (v.gen == VE2 || useAppleRules())) {
            String rulesLang = rulesLanguage(v);
            if (rulesLang != null && !rulesLang.isEmpty()) {
                String rulesAsset = "voices/ve2/rules/" + rulesLang;
                String[] ruleFiles = app.getAssets().list(rulesAsset);
                if (ruleFiles != null && ruleFiles.length > 0)
                    copyAssetDir(rulesAsset, new File(root, "ve2/rules/" + rulesLang));
            }
        }
    }

    private String rulesLanguage(Voice v) {
        try {
            File orig = new File(v.dir, "broker.hdr.orig");
            File hdr = orig.isFile() ? orig : new File(v.dir, "broker.hdr");
            String xml = readFile(hdr);
            String ietf = brokerTag(xml, "langietf").replace('_', '-');
            if (!ietf.isEmpty()) return ietf;
            String code = brokerTag(xml, "langcode").toUpperCase(Locale.ROOT);
            String mapped = LANGCODE_TO_RULES.get(code);
            if (mapped != null) return mapped;
        } catch (IOException ignored) {
        }
        if ("ar-SA".equals(v.language)) return "ar-001";
        if ("no-NO".equals(v.language)) return "nb-NO";
        return v.language;
    }

    /**
     * Stages Apple's iOS 16 pronunciation dictionary, rules, and lid.dat (when enabled)
     * into a Gryphon voice directory via broker.hdr <RESOURCES>, since libsiritjni.so
     * does not call ve_ttsResourceLoad().
     */
    private void prepareGryphon(Voice v) throws IOException {
        File broker = new File(v.dir, "broker.hdr");
        File orig = new File(v.dir, "broker.hdr.orig");
        if (!broker.isFile()) return;
        if (!orig.isFile()) {
            writeStringAtomic(orig, readFile(broker));
        }
        String origXml = readFile(orig);

        File lidDest = new File(v.dir, "lid.dat");
        File lidStamp = new File(v.dir, ".lid.build");

        if (!useAppleRules()) {
            if (lidDest.isFile()) {
                //noinspection ResultOfMethodCallIgnored
                lidDest.delete();
            }
            if (lidStamp.isFile()) {
                //noinspection ResultOfMethodCallIgnored
                lidStamp.delete();
            }
            if (!origXml.equals(readFileOrEmpty(broker))) {
                writeStringAtomic(broker, origXml);
            }
            return;
        }

        // Stage Apple's language-identification data (lid.dat) for bilingual pronunciation.
        String commonAsset = "voices/ve2/common";
        String[] commonFiles = app.getAssets().list(commonAsset);
        if (commonFiles != null && commonFiles.length > 0) {
            File commonDir = commonDir(VE2);
            copyAssetDir(commonAsset, commonDir);
            File lidSrc = new File(commonDir, "lid.dat");
            boolean needLid = !lidStamp.isFile() || !build.equals(readFileOrEmpty(lidStamp));
            if (syncFile(lidSrc, lidDest, needLid) && needLid) {
                writeStringAtomic(lidStamp, build);
            }
        }

        String rulesLang = rulesLanguage(v);
        if (rulesLang == null || rulesLang.isEmpty()) {
            if (!origXml.equals(readFileOrEmpty(broker))) writeStringAtomic(broker, origXml);
            return;
        }

        String rulesAsset = "voices/ve2/rules/" + rulesLang;
        String[] ruleFiles = app.getAssets().list(rulesAsset);
        if (ruleFiles == null || ruleFiles.length == 0) {
            if (!origXml.equals(readFileOrEmpty(broker))) writeStringAtomic(broker, origXml);
            return;
        }

        File rulesDir = new File(root, "ve2/rules/" + rulesLang);
        copyAssetDir(rulesAsset, rulesDir);

        File rulesStamp = new File(v.dir, ".rules.build");
        boolean needCopy = !rulesStamp.isFile() || !build.equals(readFileOrEmpty(rulesStamp));
        File udctDest = new File(v.dir, "apple_userdct.dat");
        File overDest = new File(v.dir, "apple_override_rules.dat");
        File userDest = new File(v.dir, "apple_user_rules.dat");

        boolean hasUdct = syncFile(new File(rulesDir, "userdct.dat"), udctDest, needCopy);
        boolean hasOver = syncFile(new File(rulesDir, "override.rules"), overDest, needCopy);
        boolean hasUser = syncFile(new File(rulesDir, "user.rules"), userDest, needCopy);
        if (needCopy) writeStringAtomic(rulesStamp, build);

        String patched = injectGryphonResources(origXml, hasUdct, hasOver, hasUser);
        if (!patched.equals(readFileOrEmpty(broker))) {
            writeStringAtomic(broker, patched);
        }
    }

    private static String injectGryphonResources(String xml, boolean hasUdct, boolean hasOver, boolean hasUser) {
        if (!hasUdct && !hasOver && !hasUser) return xml;
        StringBuilder before = new StringBuilder();
        if (hasOver) {
            before.append("\n  <RESOURCE content-type=\"application/x-vocalizer-rettt+text;loader=broker\">apple_override_rules</RESOURCE>");
        }
        StringBuilder after = new StringBuilder();
        if (hasUdct) {
            after.append("  <RESOURCE content-type=\"application/edct-bin-dictionary;loader=broker\">apple_userdct</RESOURCE>\n");
        }
        if (hasUser) {
            after.append("  <RESOURCE content-type=\"application/x-vocalizer-rettt+text;loader=broker\">apple_user_rules</RESOURCE>\n");
        }
        int openRes = xml.indexOf("<RESOURCES>");
        int closeRes = xml.indexOf("</RESOURCES>");
        if (openRes >= 0 && closeRes > openRes) {
            int afterOpen = openRes + "<RESOURCES>".length();
            return xml.substring(0, afterOpen)
                    + before
                    + xml.substring(afterOpen, closeRes)
                    + after
                    + xml.substring(closeRes);
        }
        int closeHeader = xml.indexOf("</HEADER>");
        if (closeHeader >= 0) {
            return xml.substring(0, closeHeader)
                    + "  <RESOURCES>" + before + "\n" + after + "  </RESOURCES>\n"
                    + xml.substring(closeHeader);
        }
        return xml;
    }

    private static boolean syncFile(File src, File dest, boolean force) throws IOException {
        if (!src.isFile() || src.length() == 0) return false;
        if (!force && dest.isFile() && dest.length() == src.length()) return true;
        File tmp = new File(dest.getPath() + ".tmp");
        try (InputStream in = new FileInputStream(src);
             OutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        }
        //noinspection ResultOfMethodCallIgnored
        dest.delete();
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp + " to " + dest);
        return true;
    }

    static void writeStringAtomic(File dest, String content) throws IOException {
        File tmp = new File(dest.getPath() + ".tmp");
        try (OutputStream out = new FileOutputStream(tmp)) {
            out.write(content.getBytes(StandardCharsets.UTF_8));
        }
        //noinspection ResultOfMethodCallIgnored
        dest.delete();
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp + " to " + dest);
    }

    private static String readFileOrEmpty(File f) {
        try {
            return readFile(f);
        } catch (IOException e) {
            return "";
        }
    }

    private void copyAssetDir(String asset, File dest) throws IOException {
        File stamp = new File(dest, ".build");
        if (stamp.isFile() && build.equals(readFile(stamp))) return;
        File tmp = new File(dest.getPath() + ".tmp");
        deleteTree(tmp);
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        AssetManager am = app.getAssets();
        byte[] buf = new byte[1 << 16];
        copyAssetTree(am, asset, tmp, buf);
        try (OutputStream out = new FileOutputStream(new File(tmp, ".build"))) {
            out.write(build.getBytes(StandardCharsets.UTF_8));
        }
        deleteTree(dest);
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp + " to " + dest);
    }

    private static void copyAssetTree(AssetManager am, String asset, File dest, byte[] buf) throws IOException {
        String[] entries = am.list(asset);
        if (entries == null) return;
        for (String f : entries) {
            String childAsset = asset + "/" + f;
            String[] sub = am.list(childAsset);
            File target = new File(dest, f);
            if (sub != null && sub.length > 0) {
                if (!target.isDirectory() && !target.mkdirs())
                    throw new IOException("cannot create " + target);
                copyAssetTree(am, childAsset, target, buf);
            } else {
                try (InputStream in = am.open(childAsset);
                     OutputStream out = new FileOutputStream(target)) {
                    for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
                }
            }
        }
    }

    static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }

    static String brokerTag(String xml, String tag) {
        int a = xml.indexOf("<" + tag + ">");
        int b = xml.indexOf("</" + tag + ">");
        if (a < 0 || b < a) return "";
        return xml.substring(a + tag.length() + 2, b).trim();
    }

    private String readAsset(String name) throws IOException {
        try (InputStream in = app.getAssets().open(name)) {
            return readAll(in);
        }
    }

    static String readFile(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in);
        }
    }

    private static String readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[8192];
        for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        return out.toString("UTF-8");
    }
}
