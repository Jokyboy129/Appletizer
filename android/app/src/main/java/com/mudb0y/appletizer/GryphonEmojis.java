package com.mudb0y.appletizer;

import android.content.Context;
import android.util.Log;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Map;

/**
 * Replaces Unicode emojis and symbols with spoken names from assets/emojis/<lang>.txt
 * before handing text to the Gryphon engine.
 */
final class GryphonEmojis {
    private static final String TAG = "Appletizer";

    private static String loadedLang;
    private static Map<String, String> table;
    private static int maxCodePoints;

    private GryphonEmojis() {}

    static String emojiLang(String bcp47) {
        if (bcp47 == null || bcp47.isEmpty()) return "en";
        if (bcp47.startsWith("zh")) return bcp47;
        int dash = bcp47.indexOf('-');
        return dash > 0 ? bcp47.substring(0, dash) : bcp47;
    }

    private static synchronized void ensureLoaded(Context ctx, String lang) {
        String key = (lang == null || lang.isEmpty()) ? "en" : lang;
        if (key.equals(loadedLang) && table != null) return;
        if (!load(ctx, key) && !"en".equals(key)) {
            load(ctx, "en");
        }
    }

    private static boolean load(Context ctx, String lang) {
        String path = "emojis/" + lang + ".txt";
        try (InputStream in = ctx.getAssets().open(path);
             BufferedReader br = new BufferedReader(new InputStreamReader(in, StandardCharsets.UTF_8))) {
            Map<String, String> map = new HashMap<>(2048);
            int maxCp = 1;
            for (String line; (line = br.readLine()) != null; ) {
                int eq = line.indexOf('=');
                if (eq <= 0 || eq >= line.length() - 1) continue;
                String k = line.substring(0, eq).trim();
                String v = line.substring(eq + 1).trim();
                if (k.isEmpty() || v.isEmpty()) continue;
                map.put(k, v);
                int count = 1;
                for (int i = 0; i < k.length(); i++) {
                    if (k.charAt(i) == '_') count++;
                }
                if (count > maxCp) maxCp = count;
            }
            table = map;
            maxCodePoints = maxCp;
            loadedLang = lang;
            return true;
        } catch (IOException e) {
            Log.d(TAG, "no emoji table for " + lang);
            return false;
        }
    }

    private static boolean isSkipped(int cp) {
        return cp == 0xFE0F || cp == 0xFE0E || cp == 0x200D
                || (cp >= 0x1F3FB && cp <= 0x1F3FF);
    }

    /** Replaces known emojis/symbols and strips any leftover surrogates or control chars. */
    static String preprocess(Context ctx, String bcp47, String text) {
        if (text == null || text.isEmpty()) return "";
        String replaced = replace(ctx, emojiLang(bcp47), text);
        return sanitize(replaced);
    }

    private static String replace(Context ctx, String lang, String text) {
        ensureLoaded(ctx, lang);
        Map<String, String> map;
        int maxCp;
        synchronized (GryphonEmojis.class) {
            map = table;
            maxCp = maxCodePoints;
        }
        if (map == null || map.isEmpty()) return text;

        int len = text.length();
        StringBuilder out = null;
        String[] hexes = new String[maxCp];
        int[] ends = new int[maxCp];

        int i = 0;
        while (i < len) {
            int count = 0;
            int pos = i;
            while (pos < len && count < maxCp) {
                int cp = text.codePointAt(pos);
                int cc = Character.charCount(cp);
                if (isSkipped(cp)) {
                    pos += cc;
                    continue;
                }
                hexes[count] = Integer.toHexString(cp);
                pos += cc;
                ends[count] = pos;
                count++;
            }

            String match = null;
            int matchEnd = -1;
            for (int n = count; n >= 1 && match == null; n--) {
                StringBuilder key = new StringBuilder(hexes[0]);
                for (int j = 1; j < n; j++) {
                    key.append('_').append(hexes[j]);
                }
                String found = map.get(key.toString());
                if (found != null) {
                    match = found;
                    matchEnd = ends[n - 1];
                }
            }

            if (match != null) {
                if (out == null) {
                    out = new StringBuilder(len + 24);
                    out.append(text, 0, i);
                }
                out.append(' ').append(match).append(' ');
                i = matchEnd;
            } else {
                int cp = text.codePointAt(i);
                int cc = Character.charCount(cp);
                if (out != null) out.append(text, i, i + cc);
                i += cc;
            }
        }
        return out != null ? out.toString() : text;
    }

    /** Strips any remaining UTF-16 surrogates or C0 control characters that can crash libsiritts. */
    private static String sanitize(String s) {
        int len = s.length();
        StringBuilder out = null;
        for (int i = 0; i < len; i++) {
            char c = s.charAt(i);
            boolean bad = (c >= 0xD800 && c <= 0xDFFF)
                    || (c < 0x20 && c != '\n' && c != '\r' && c != '\t')
                    || c == 0xFE0F || c == 0xFE0E || c == 0x200D;
            if (bad) {
                if (out == null) {
                    out = new StringBuilder(len);
                    out.append(s, 0, i);
                }
                out.append(' ');
            } else if (out != null) {
                out.append(c);
            }
        }
        return out != null ? out.toString() : s;
    }
}
