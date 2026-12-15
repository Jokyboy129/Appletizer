package com.mudb0y.appletizer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.CRC32;
import java.util.zip.GZIPInputStream;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Fetches voice packs from Apple, checks them, and unpacks them. */
public class DownloadService extends Service {
    static final String EXTRA_PACK = "pack";
    static final String ACTION_CANCEL = "com.mudb0y.appletizer.CANCEL";
    private static final String CHANNEL = "downloads";
    private static final int ONGOING_ID = 1;
    private static final String TAG = "Appletizer";

    enum Phase { QUEUED, DOWNLOADING, INSTALLING, FAILED }

    static final class State {
        volatile Phase phase = Phase.QUEUED;
        volatile int percent;
        volatile String error;
    }

    private static final Map<String, State> states = new ConcurrentHashMap<>();
    private static final List<Runnable> listeners = new CopyOnWriteArrayList<>();
    private static final Set<String> cancelled = ConcurrentHashMap.newKeySet();

    static State state(VoiceStore.Pack p) {
        return states.get(p.key());
    }

    static void addListener(Runnable r) {
        listeners.add(r);
    }

    static void removeListener(Runnable r) {
        listeners.remove(r);
    }

    private static void changed() {
        for (Runnable r : listeners) r.run();
    }

    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final AtomicInteger pending = new AtomicInteger();
    private final AtomicInteger doneIds = new AtomicInteger(100);
    private NotificationManager nm;
    private VoiceStore store;

    @Override
    public void onCreate() {
        super.onCreate();
        store = VoiceStore.get(this);
        nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL,
                getString(R.string.channel_downloads), NotificationManager.IMPORTANCE_LOW));
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String key = intent == null ? null : intent.getStringExtra(EXTRA_PACK);
        VoiceStore.Pack p = key == null ? null : store.pack(key);
        if (p == null) {
            stopIfIdle();
            return START_NOT_STICKY;
        }
        if (ACTION_CANCEL.equals(intent.getAction())) {
            cancelled.add(key);
            stopIfIdle();
            return START_NOT_STICKY;
        }
        State s = states.get(key);
        if (s != null && s.phase != Phase.FAILED) return START_NOT_STICKY;
        cancelled.remove(key);
        states.put(key, new State());
        changed();
        pending.incrementAndGet();
        Notification n = progress(label(p), getString(R.string.notif_downloading, label(p)), 0);
        if (Build.VERSION.SDK_INT >= 29)
            startForeground(ONGOING_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        else
            startForeground(ONGOING_ID, n);
        worker.submit(() -> run(p));
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        worker.shutdownNow();
        super.onDestroy();
    }

    private String label(VoiceStore.Pack p) {
        return getString(R.string.pack_label, Locale.forLanguageTag(p.language).getDisplayName(),
                p.name, getString(p.gen.era));
    }

    private void run(VoiceStore.Pack p) {
        String key = p.key();
        State s = states.get(key);
        File archive = new File(getCacheDir(), key + (p.url.endsWith(".pkg") ? ".pkg" : ".zip"));
        try {
            if (p.gen == VoiceStore.NEURAL_SIRI) {
                s.phase = Phase.DOWNLOADING;
                changed();
                downloadAndInstallNeuralSiri(key, p, s);
                states.remove(key);
                finished(getString(R.string.notif_installed, label(p)));
                return;
            }
            s.phase = Phase.DOWNLOADING;
            changed();
            download(key, p, archive, s);
            s.phase = Phase.INSTALLING;
            changed();
            nm.notify(ONGOING_ID, progress(label(p), getString(R.string.notif_installing, label(p)), -1));
            if (!p.sha1.isEmpty()) {
                String sum = digest(archive, "SHA-1");
                if (!sum.equalsIgnoreCase(p.sha1))
                    throw new IOException("checksum mismatch, the download was damaged");
            }
            if (p.gen == VoiceStore.GRYPHON) installGryphon(p, archive);
            else if (p.gen == VoiceStore.MACINTALK) installMacinTalk(p, archive);
            else if (p.url.endsWith(".pkg")) installPkg(p, archive);
            else install(p, archive);
            //noinspection ResultOfMethodCallIgnored
            archive.delete();
            states.remove(key);
            finished(getString(R.string.notif_installed, label(p)));
        } catch (Exception e) {
            if (cancelled.remove(key)) {
                //noinspection ResultOfMethodCallIgnored
                archive.delete();
                states.remove(key);
            } else {
                Log.w(TAG, "downloading " + key, e);
                s.phase = Phase.FAILED;
                s.error = e.getMessage();
                finished(getString(R.string.notif_failed, label(p), e.getMessage()));
            }
        } finally {
            changed();
            if (pending.decrementAndGet() == 0) {
                stopForeground(STOP_FOREGROUND_REMOVE);
                stopSelf();
            }
        }
    }

    private void download(String key, VoiceStore.Pack p, File zip, State s) throws IOException {
        long have = zip.isFile() ? zip.length() : 0;
        if (have > p.bytes) {
            //noinspection ResultOfMethodCallIgnored
            zip.delete();
            have = 0;
        }
        if (have == p.bytes) return;
        HttpURLConnection c = (HttpURLConnection) new URL(p.url).openConnection();
        c.setConnectTimeout(20000);
        c.setReadTimeout(30000);
        if (have > 0) c.setRequestProperty("Range", "bytes=" + have + "-");
        int code = c.getResponseCode();
        boolean append = code == HttpURLConnection.HTTP_PARTIAL;
        if (code != HttpURLConnection.HTTP_OK && !append) throw new IOException("Apple's server answered " + code);
        if (!append) have = 0;
        int lastShown = -1;
        try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(zip, append)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) {
                if (cancelled.contains(key)) throw new IOException("cancelled");
                out.write(buf, 0, n);
                have += n;
                int pct = (int) (have * 100 / p.bytes);
                if (pct != s.percent) {
                    s.percent = pct;
                    changed();
                }
                if (pct / 5 != lastShown) {
                    lastShown = pct / 5;
                    nm.notify(ONGOING_ID, progress(label(p), getString(R.string.notif_downloading, label(p)), pct));
                }
            }
        } finally {
            c.disconnect();
        }
        if (have != p.bytes) throw new IOException("download ended early");
    }

    /**
     * Like iOS: everything below AssetData/<pack>/ keeps its place, so a pack
     * holding a compact and a premium voice keeps them in their own folders,
     * and broker.hdr.asset loses its suffix. Siri packs keep their files
     * straight in AssetData/.
     */
    private void install(VoiceStore.Pack p, File zip) throws IOException {
        File dest = store.packDir(p);
        File tmp = new File(dest.getPath() + ".tmp");
        VoiceStore.deleteTree(tmp);
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        try (ZipInputStream z = new ZipInputStream(new FileInputStream(zip))) {
            byte[] buf = new byte[1 << 16];
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                String[] parts = e.getName().split("/");
                if (e.isDirectory() || parts.length < 2 || !parts[0].equals("AssetData")) continue;
                String name = parts[parts.length - 1];
                if (name.endsWith(".plist") || name.contains("..")) continue;
                if (name.equals("broker.hdr.asset") || name.endsWith(".hdr")) name = "broker.hdr";
                File dir = tmp;
                for (int i = parts.length > 2 ? 2 : 1; i < parts.length - 1; i++) {
                    if (parts[i].equals("..")) throw new IOException("the pack has a bad path");
                    dir = new File(dir, parts[i]);
                }
                if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create " + dir);
                try (OutputStream out = new FileOutputStream(new File(dir, name))) {
                    for (int n; (n = z.read(buf)) > 0; ) out.write(buf, 0, n);
                }
            }
        }
        for (String f : p.folders)
            if (!new File(new File(tmp, f), "broker.hdr").isFile())
                throw new IOException("the pack has no broker header");
        VoiceStore.deleteTree(dest);
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp);
    }

    /**
     * Apple Gryphon Siri packs: extract everything below AssetData/ preserving
     * relative paths, verify broker.hdr + adat, and apply voice-specific fixes
     * (Nora phrs removal, Hebrew/Thai phbk senttype codebook patching).
     */
    private void installGryphon(VoiceStore.Pack p, File zip) throws IOException {
        File dest = store.packDir(p);
        File tmp = new File(dest.getPath() + ".tmp");
        VoiceStore.deleteTree(tmp);
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        String tmpCanonical = tmp.getCanonicalPath();
        try (ZipInputStream z = new ZipInputStream(new FileInputStream(zip))) {
            byte[] buf = new byte[1 << 16];
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                if (e.isDirectory()) continue;
                String name = e.getName();
                int idx = name.indexOf("AssetData/");
                if (idx < 0) continue;
                String rel = name.substring(idx + "AssetData/".length());
                if (rel.isEmpty() || rel.endsWith("/") || rel.contains("..")) continue;
                File outFile = new File(tmp, rel);
                if (!outFile.getCanonicalPath().startsWith(tmpCanonical + File.separator)) {
                    throw new IOException("the pack has a bad path");
                }
                File parent = outFile.getParentFile();
                if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                    throw new IOException("cannot create " + parent);
                }
                try (OutputStream out = new FileOutputStream(outFile)) {
                    for (int n; (n = z.read(buf)) > 0; ) out.write(buf, 0, n);
                }
            }
        }
        File broker = new File(tmp, "broker.hdr");
        File adat = new File(tmp, "adat");
        if (!broker.isFile() || !adat.isFile() || adat.length() == 0) {
            VoiceStore.deleteTree(tmp);
            throw new IOException("the Gryphon pack is missing broker.hdr or adat");
        }
        if (p.deletePhrs) {
            File phrs = new File(tmp, "phrs");
            if (phrs.isFile()) {
                //noinspection ResultOfMethodCallIgnored
                phrs.delete();
            }
        }
        if ("he-IL".equalsIgnoreCase(p.language)
                || "yasmin".equals(p.gryphonId)
                || "ziv".equals(p.gryphonId)) {
            patchSenttypePhbk(new File(tmp, "phbk"), new String[] {"null", "*", "(null)"});
        }
        if ("th-TH".equalsIgnoreCase(p.language)) {
            patchSenttypePhbk(new File(tmp, "phbk"), new String[] {"0", "1", "2"});
        }
        AppletizerTtsService.evict(this, p);
        VoiceStore.deleteTree(dest);
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp);
        for (int i = 0; i < p.names.length; i++) {
            GryphonEngine.forgetSafety(this, VoiceStore.Voice.voiceId(
                    p.language, p.names[i], p.footprints[i], p.gen));
        }
    }

    private static final class RemoteZipEntry {
        final String rel;
        final int method;
        final long crc32, compSize, uncompSize, localOff;
        final int nameLen, extraLen;

        RemoteZipEntry(String rel, int method, long crc32, long compSize, long uncompSize,
                       long localOff, int nameLen, int extraLen) {
            this.rel = rel;
            this.method = method;
            this.crc32 = crc32;
            this.compSize = compSize;
            this.uncompSize = uncompSize;
            this.localOff = localOff;
            this.nameLen = nameLen;
            this.extraLen = extraLen;
        }
    }

    private static boolean wantNeuralMember(String name) {
        if (name.endsWith("/") || !name.startsWith("AssetData/")) return false;
        String rel = name.substring("AssetData/".length());
        if (rel.isEmpty() || rel.contains("..")) return false;
        if (rel.equals("gryphon.cfg") || rel.equals("broker.hdr") || rel.equals("broker.hdr.asset"))
            return true;
        if (rel.startsWith("tacotron16/")) return true;
        if (rel.startsWith("wavernn_h448")
                && (rel.endsWith(".weights") || rel.endsWith(".net") || rel.endsWith(".shape")))
            return true;
        return rel.startsWith("clc_") || rel.startsWith("udct_")
                || rel.startsWith("rlst_") || rel.startsWith("uselect_");
    }

    private static int u16le(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8);
    }

    private static long u32le(byte[] b, int off) {
        return (b[off] & 0xFFL) | ((b[off + 1] & 0xFFL) << 8)
                | ((b[off + 2] & 0xFFL) << 16) | ((b[off + 3] & 0xFFL) << 24);
    }

    private byte[] fetchRangeBytes(String urlStr, long start, long end, String key) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(urlStr).openConnection();
        c.setConnectTimeout(20000);
        c.setReadTimeout(30000);
        c.setRequestProperty("Range", "bytes=" + start + "-" + end);
        try {
            int code = c.getResponseCode();
            if (code != HttpURLConnection.HTTP_PARTIAL && code != HttpURLConnection.HTTP_OK) {
                throw new IOException("Apple's server answered " + code);
            }
            ByteArrayOutputStream baos = new ByteArrayOutputStream((int) Math.min(1 << 20, end - start + 1));
            byte[] buf = new byte[1 << 15];
            try (InputStream in = c.getInputStream()) {
                for (int n; (n = in.read(buf)) > 0; ) {
                    if (cancelled.contains(key)) throw new IOException("cancelled");
                    baos.write(buf, 0, n);
                }
            }
            return baos.toByteArray();
        } finally {
            c.disconnect();
        }
    }

    private static void readExact(InputStream in, byte[] dst, int len, String key) throws IOException {
        int off = 0;
        while (off < len) {
            if (cancelled.contains(key)) throw new IOException("cancelled");
            int n = in.read(dst, off, len - off);
            if (n < 0) throw new EOFException("unexpected EOF in range stream");
            off += n;
        }
    }

    private static void skipExact(InputStream in, long n, String key) throws IOException {
        byte[] tmp = new byte[4096];
        long rem = n;
        while (rem > 0) {
            if (cancelled.contains(key)) throw new IOException("cancelled");
            int got = in.read(tmp, 0, (int) Math.min(tmp.length, rem));
            if (got < 0) throw new EOFException("unexpected EOF skipping local header");
            rem -= got;
        }
    }

    private static void extractEntryStream(InputStream compStream, RemoteZipEntry e, File outFile,
                                           String key, byte[] buf) throws IOException {
        File parent = outFile.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            throw new IOException("cannot create " + parent);
        }
        CRC32 crc = new CRC32();
        long written = 0;
        if (e.method == 0) {
            try (OutputStream out = new FileOutputStream(outFile)) {
                long rem = e.compSize;
                while (rem > 0) {
                    if (cancelled.contains(key)) throw new IOException("cancelled");
                    int n = compStream.read(buf, 0, (int) Math.min(buf.length, rem));
                    if (n < 0) throw new EOFException("truncated stored entry " + e.rel);
                    out.write(buf, 0, n);
                    crc.update(buf, 0, n);
                    rem -= n;
                    written += n;
                }
            }
        } else if (e.method == 8) {
            InputStream bounded = new InputStream() {
                long rem = e.compSize;
                @Override public int read() throws IOException {
                    if (rem <= 0) return -1;
                    int b = compStream.read();
                    if (b >= 0) rem--;
                    return b;
                }
                @Override public int read(byte[] b, int off, int len) throws IOException {
                    if (rem <= 0) return -1;
                    int n = compStream.read(b, off, (int) Math.min(len, rem));
                    if (n > 0) rem -= n;
                    return n;
                }
            };
            Inflater inf = new Inflater(true);
            try (InflaterInputStream iis = new InflaterInputStream(bounded, inf, 1 << 15);
                 OutputStream out = new FileOutputStream(outFile)) {
                for (int n; (n = iis.read(buf)) > 0; ) {
                    if (cancelled.contains(key)) throw new IOException("cancelled");
                    out.write(buf, 0, n);
                    crc.update(buf, 0, n);
                    written += n;
                }
            } finally {
                inf.end();
            }
        } else {
            throw new IOException("unsupported zip method " + e.method + " for " + e.rel);
        }
        if (written != e.uncompSize || crc.getValue() != e.crc32) {
            throw new IOException("corrupted entry " + e.rel);
        }
    }

    /**
     * Selectively downloads only the Neural Siri components (~65 MB instead of ~417 MB)
     * from Apple's MobileAsset ZIP via HTTP Range requests on the ZIP Central Directory.
     */
    private void downloadAndInstallNeuralSiri(String key, VoiceStore.Pack p, State s) throws IOException {
        long zipSize = p.zipBytes;
        if (zipSize <= 0) {
            HttpURLConnection hc = (HttpURLConnection) new URL(p.url).openConnection();
            hc.setRequestMethod("HEAD");
            hc.setConnectTimeout(20000);
            hc.setReadTimeout(20000);
            try {
                zipSize = hc.getContentLengthLong();
            } finally {
                hc.disconnect();
            }
        }
        if (zipSize <= 22) throw new IOException("invalid remote zip size");

        long tailStart = Math.max(0, zipSize - 65558);
        byte[] tail = fetchRangeBytes(p.url, tailStart, zipSize - 1, key);
        int eocd = -1;
        for (int i = tail.length - 22; i >= 0; i--) {
            if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
                eocd = i;
                break;
            }
        }
        if (eocd < 0) throw new IOException("remote zip missing EOCD");
        long cdSize = u32le(tail, eocd + 12);
        long cdOff = u32le(tail, eocd + 16);
        byte[] cd = fetchRangeBytes(p.url, cdOff, cdOff + cdSize - 1, key);

        List<RemoteZipEntry> entries = new ArrayList<>();
        long totalComp = 0;
        int pos = 0;
        while (pos + 46 <= cd.length && cd[pos] == 0x50 && cd[pos + 1] == 0x4B
                && cd[pos + 2] == 0x01 && cd[pos + 3] == 0x02) {
            int method = u16le(cd, pos + 10);
            long crc32 = u32le(cd, pos + 16);
            long comp = u32le(cd, pos + 20);
            long uncomp = u32le(cd, pos + 24);
            int nl = u16le(cd, pos + 28);
            int el = u16le(cd, pos + 30);
            int cl = u16le(cd, pos + 32);
            long loff = u32le(cd, pos + 42);
            String name = new String(cd, pos + 46, nl, StandardCharsets.UTF_8);
            pos += 46 + nl + el + cl;
            if (wantNeuralMember(name)) {
                String rel = name.substring("AssetData/".length());
                if (rel.equals("broker.hdr.asset")) rel = "broker.hdr";
                entries.add(new RemoteZipEntry(rel, method, crc32, comp, uncomp, loff, nl, el));
                totalComp += comp;
            }
        }
        if (entries.isEmpty() || totalComp <= 0) {
            throw new IOException("no neural voice data found in Apple package");
        }
        entries.sort(Comparator.comparingLong(e -> e.localOff));

        File dest = store.packDir(p);
        File tmp = new File(dest.getPath() + ".tmp");
        VoiceStore.deleteTree(tmp);
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        String tmpCanonical = tmp.getCanonicalPath();

        final long totalBytes = totalComp;
        long[] doneComp = {0};
        int[] lastShown = {-1};
        byte[] buf = new byte[1 << 16];
        byte[] lh = new byte[30];

        Runnable updateProgress = () -> {
            int pct = (int) Math.min(99, doneComp[0] * 100 / totalBytes);
            if (pct != s.percent) {
                s.percent = pct;
                changed();
            }
            if (pct / 5 != lastShown[0]) {
                lastShown[0] = pct / 5;
                nm.notify(ONGOING_ID, progress(label(p), getString(R.string.notif_downloading, label(p)), pct));
            }
        };

        try {
            int idx = 0;
            while (idx < entries.size()) {
                if (cancelled.contains(key)) throw new IOException("cancelled");
                RemoteZipEntry first = entries.get(idx);
                if (first.compSize >= (1 << 20)) {
                    /* Stream large entries (>= 1 MB) directly from HTTP to disk */
                    File outFile = new File(tmp, first.rel);
                    if (!outFile.getCanonicalPath().startsWith(tmpCanonical + File.separator)) {
                        throw new IOException("bad path in pack");
                    }
                    long reqEnd = Math.min(zipSize - 1,
                            first.localOff + 30 + first.nameLen + Math.max(first.extraLen, 1024) + first.compSize);
                    HttpURLConnection c = (HttpURLConnection) new URL(p.url).openConnection();
                    c.setConnectTimeout(20000);
                    c.setReadTimeout(30000);
                    c.setRequestProperty("Range", "bytes=" + first.localOff + "-" + reqEnd);
                    try {
                        int code = c.getResponseCode();
                        if (code != HttpURLConnection.HTTP_PARTIAL && code != HttpURLConnection.HTTP_OK) {
                            throw new IOException("Apple's server answered " + code);
                        }
                        try (InputStream rawIn = c.getInputStream()) {
                            readExact(rawIn, lh, 30, key);
                            if (lh[0] != 0x50 || lh[1] != 0x4B || lh[2] != 0x03 || lh[3] != 0x04) {
                                throw new IOException("bad local header for " + first.rel);
                            }
                            int lnl = u16le(lh, 26);
                            int lel = u16le(lh, 28);
                            skipExact(rawIn, lnl + lel, key);
                            InputStream tracked = new InputStream() {
                                @Override public int read() throws IOException {
                                    int b = rawIn.read();
                                    if (b >= 0) { doneComp[0]++; updateProgress.run(); }
                                    return b;
                                }
                                @Override public int read(byte[] b, int off, int len) throws IOException {
                                    int n = rawIn.read(b, off, len);
                                    if (n > 0) { doneComp[0] += n; updateProgress.run(); }
                                    return n;
                                }
                            };
                            extractEntryStream(tracked, first, outFile, key, buf);
                        }
                    } finally {
                        c.disconnect();
                    }
                    idx++;
                } else {
                    /* Coalesce nearby small entries (< 1 MB) into one Range request */
                    int j = idx;
                    long batchStart = first.localOff;
                    long batchEnd = Math.min(zipSize - 1,
                            first.localOff + 30 + first.nameLen + Math.max(first.extraLen, 512) + first.compSize);
                    while (j + 1 < entries.size()) {
                        RemoteZipEntry nxt = entries.get(j + 1);
                        if (nxt.compSize >= (1 << 20)) break;
                        long nxtEnd = Math.min(zipSize - 1,
                                nxt.localOff + 30 + nxt.nameLen + Math.max(nxt.extraLen, 512) + nxt.compSize);
                        if (nxt.localOff - batchEnd > (128 << 10)) break;
                        if (nxtEnd - batchStart > (4 << 20)) break;
                        batchEnd = Math.max(batchEnd, nxtEnd);
                        j++;
                    }
                    byte[] batch = fetchRangeBytes(p.url, batchStart, batchEnd, key);
                    for (int k = idx; k <= j; k++) {
                        RemoteZipEntry e = entries.get(k);
                        File outFile = new File(tmp, e.rel);
                        if (!outFile.getCanonicalPath().startsWith(tmpCanonical + File.separator)) {
                            throw new IOException("bad path in pack");
                        }
                        int off = (int) (e.localOff - batchStart);
                        if (off < 0 || off + 30 > batch.length
                                || batch[off] != 0x50 || batch[off + 1] != 0x4B
                                || batch[off + 2] != 0x03 || batch[off + 3] != 0x04) {
                            throw new IOException("bad local header for " + e.rel);
                        }
                        int lnl = u16le(batch, off + 26);
                        int lel = u16le(batch, off + 28);
                        int dataOff = off + 30 + lnl + lel;
                        if (dataOff + e.compSize > batch.length) {
                            throw new IOException("truncated batch entry " + e.rel);
                        }
                        extractEntryStream(new ByteArrayInputStream(batch, dataOff, (int) e.compSize),
                                e, outFile, key, buf);
                        doneComp[0] += e.compSize;
                        updateProgress.run();
                    }
                    idx = j + 1;
                }
            }

            s.phase = Phase.INSTALLING;
            changed();
            nm.notify(ONGOING_ID, progress(label(p), getString(R.string.notif_installing, label(p)), -1));

            File broker = new File(tmp, "broker.hdr");
            File cfg = new File(tmp, "gryphon.cfg");
            File nitro = new File(tmp, "tacotron16/code.nitroir");
            File wrnn = new File(tmp, "wavernn_h448_s0.0_fp32.sub2.gumbel.16.espresso.weights");
            if (!broker.isFile() || !cfg.isFile() || !nitro.isFile() || nitro.length() == 0
                    || !wrnn.isFile() || wrnn.length() == 0) {
                throw new IOException("downloaded neural voice is incomplete");
            }
            AppletizerTtsService.evict(this, p);
            VoiceStore.deleteTree(dest);
            if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp);
        } catch (IOException ex) {
            VoiceStore.deleteTree(tmp);
            throw ex;
        }
    }

    /**
     * Apple MacinTalk Pro / MEOW (Agnes, Bruce, Victoria, Vicki, Alex) packs:
     * extract AssetData/Contents/Resources/* (VoiceDescription, PCMWave, optional PitchCoeffs.plist)
     * and write broker.hdr so VoiceStore and engine.c recognize the voice.
     */
    private void installMacinTalk(VoiceStore.Pack p, File zip) throws IOException {
        File dest = store.packDir(p);
        File tmp = new File(dest.getPath() + ".tmp");
        VoiceStore.deleteTree(tmp);
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        String tmpCanonical = tmp.getCanonicalPath();
        try (ZipInputStream z = new ZipInputStream(new FileInputStream(zip))) {
            byte[] buf = new byte[1 << 16];
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                if (e.isDirectory()) continue;
                String name = e.getName();
                int idx = name.indexOf("AssetData/Contents/");
                if (idx < 0) continue;
                String rel = name.substring(idx + "AssetData/Contents/".length());
                if (rel.isEmpty() || rel.endsWith("/") || rel.contains("..")) continue;
                File outFile = new File(tmp, rel);
                if (!outFile.getCanonicalPath().startsWith(tmpCanonical + File.separator)) {
                    throw new IOException("the pack has a bad path");
                }
                File parent = outFile.getParentFile();
                if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                    throw new IOException("cannot create " + parent);
                }
                try (OutputStream out = new FileOutputStream(outFile)) {
                    for (int n; (n = z.read(buf)) > 0; ) out.write(buf, 0, n);
                }
            }
        }
        File vd = new File(tmp, "Resources/VoiceDescription");
        if (!vd.isFile() || vd.length() < 32) {
            VoiceStore.deleteTree(tmp);
            throw new IOException("the MacinTalk pack is missing VoiceDescription");
        }
        String hdr = "<macintalk>\n"
                + "  <langietf>" + p.language + "</langietf>\n"
                + "  <language>American English</language>\n"
                + "  <voice>" + p.name + "</voice>\n"
                + "  <frequencyhz>22050</frequencyhz>\n"
                + "</macintalk>\n";
        VoiceStore.writeStringAtomic(new File(tmp, "broker.hdr"), hdr);
        AppletizerTtsService.evict(this, p);
        VoiceStore.deleteTree(dest);
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp + " to " + dest);
    }

    /** Adds missing senttype codebook keys to phbk JSON so Hebrew and Thai Gryphon voices don't crash. */
    private static void patchSenttypePhbk(File phbk, String[] keys) {
        if (phbk == null || !phbk.isFile()) return;
        try {
            String raw = VoiceStore.readFile(phbk);
            JSONObject root = new JSONObject(raw);
            JSONObject senttype = root.optJSONObject("senttype");
            if (senttype == null) return;
            JSONArray names = senttype.names();
            if (names == null || names.length() == 0) return;
            String templateKey = names.getString(names.length() >= 2 ? 1 : 0);
            JSONArray template = senttype.getJSONArray(templateKey);
            int added = 0;
            for (String key : keys) {
                if (!senttype.has(key)) {
                    JSONArray copy = new JSONArray();
                    for (int i = 0; i < template.length(); i++) copy.put(template.get(i));
                    senttype.put(key, copy);
                    added++;
                }
            }
            if (added == 0) return;
            root.put("senttype", senttype);
            byte[] outBytes = root.toString().getBytes(StandardCharsets.UTF_8);
            try (OutputStream out = new FileOutputStream(phbk)) {
                out.write(outBytes);
                out.flush();
            }
            Log.i(TAG, "patched phbk senttype (+" + added + " keys)");
        } catch (Exception e) {
            Log.w(TAG, "phbk senttype patch failed (ignored)", e);
        }
    }

    private static final Pattern PKG_PCMWAVE =
            Pattern.compile("(?:^|/)([^/]+)\\.SpeechVoice/Contents/Resources/PCMWave$");

    /**
     * Mac OS X 10.7-10.8 software-update packages: xar -> Payload (gzip) ->
     * cpio -> <Name>.SpeechVoice/Contents/Resources/PCMWave (tar with ROT13 names).
     */
    private void installPkg(VoiceStore.Pack p, File pkg) throws IOException {
        File dest = store.packDir(p);
        File tmp = new File(dest.getPath() + ".tmp");
        VoiceStore.deleteTree(tmp);
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        try (InputStream in = new FileInputStream(pkg)) {
            byte[] head = new byte[28];
            readFully(in, head, 0, 28);
            if (head[0] != 'x' || head[1] != 'a' || head[2] != 'r' || head[3] != '!')
                throw new IOException("not a flat package");
            int hsize = ((head[4] & 0xff) << 8) | (head[5] & 0xff);
            long tocC = be64(head, 8);
            skipFully(in, hsize - 28);
            byte[] tocz = new byte[(int) tocC];
            readFully(in, tocz, 0, tocz.length);
            String toc = new String(inflateAll(tocz), StandardCharsets.UTF_8);
            long off = -1, len = -1;
            Matcher fm = Pattern.compile("<file\\b.*?</file>", Pattern.DOTALL).matcher(toc);
            while (fm.find()) {
                String block = fm.group();
                if (!block.contains("<name>Payload</name>")) continue;
                Matcher mo = Pattern.compile("<offset>(\\d+)</offset>").matcher(block);
                Matcher ml = Pattern.compile("<length>(\\d+)</length>").matcher(block);
                if (mo.find() && ml.find()) {
                    off = Long.parseLong(mo.group(1));
                    len = Long.parseLong(ml.group(1));
                }
            }
            if (off < 0) throw new IOException("the package has no Payload");
            skipFully(in, off);
            try (InputStream payload = new GZIPInputStream(new BoundedInput(in, len), 1 << 16)) {
                extractCpioPcmWave(payload, tmp, p.folders.length > 1);
            }
        }
        for (String f : p.folders)
            if (!new File(new File(tmp, f), "broker.hdr").isFile())
                throw new IOException("the pack has no broker header");
        VoiceStore.deleteTree(dest);
        if (!tmp.renameTo(dest)) throw new IOException("cannot move " + tmp);
    }

    private static void extractCpioPcmWave(InputStream s, File tmp, boolean paired) throws IOException {
        byte[] magic = new byte[6];
        while (true) {
            readFully(s, magic, 0, 6);
            String m = new String(magic, StandardCharsets.ISO_8859_1);
            long size, pad;
            String name;
            if (m.equals("070707")) {
                byte[] h = new byte[70];
                readFully(s, h, 0, 70);
                int namesize = Integer.parseInt(new String(h, 53, 6, StandardCharsets.ISO_8859_1), 8);
                size = Long.parseLong(new String(h, 59, 11, StandardCharsets.ISO_8859_1), 8);
                byte[] nb = new byte[namesize];
                readFully(s, nb, 0, namesize);
                name = new String(nb, 0, Math.max(0, namesize - 1), StandardCharsets.UTF_8);
                pad = 0;
            } else if (m.equals("070701") || m.equals("070702")) {
                byte[] h = new byte[104];
                readFully(s, h, 0, 104);
                size = Long.parseLong(new String(h, 48, 8, StandardCharsets.ISO_8859_1), 16);
                int namesize = Integer.parseInt(new String(h, 88, 8, StandardCharsets.ISO_8859_1), 16);
                byte[] nb = new byte[namesize];
                readFully(s, nb, 0, namesize);
                name = new String(nb, 0, Math.max(0, namesize - 1), StandardCharsets.UTF_8);
                skipFully(s, (4 - ((110 + namesize) % 4)) % 4);
                pad = (4 - (size % 4)) % 4;
            } else {
                throw new IOException("not a cpio archive");
            }
            if (name.equals("TRAILER!!!")) return;
            Matcher w = PKG_PCMWAVE.matcher(name);
            if (w.find()) {
                String voiceDir = w.group(1);
                if (paired || !voiceDir.endsWith("Compact")) {
                    BoundedInput member = new BoundedInput(s, size);
                    untarRot13(member, paired ? new File(tmp, voiceDir) : tmp);
                    member.drain();
                    skipFully(s, pad);
                    continue;
                }
            }
            skipFully(s, size);
            skipFully(s, pad);
        }
    }

    private static void untarRot13(InputStream in, File dest) throws IOException {
        if (!dest.isDirectory() && !dest.mkdirs()) throw new IOException("cannot create " + dest);
        byte[] h = new byte[512];
        byte[] buf = new byte[1 << 16];
        String longName = null;
        while (true) {
            int got = 0;
            while (got < 512) {
                int r = in.read(h, got, 512 - got);
                if (r < 0) return;
                got += r;
            }
            boolean zero = true;
            for (int i = 0; i < 512; i++) if (h[i] != 0) { zero = false; break; }
            if (zero) return;
            int end = 0;
            while (end < 100 && h[end] != 0) end++;
            String name = new String(h, 0, end, StandardCharsets.UTF_8);
            if (h[345] != 0) {
                int pe = 345;
                while (pe < 500 && h[pe] != 0) pe++;
                name = new String(h, 345, pe - 345, StandardCharsets.UTF_8) + "/" + name;
            }
            int type = h[156] & 0xff;
            long size = parseOctal(h, 124, 12);
            if (type == 'L') {
                byte[] nb = new byte[(int) size];
                readFully(in, nb, 0, nb.length);
                longName = new String(nb, 0, Math.max(0, nb.length - 1), StandardCharsets.UTF_8);
                skipFully(in, (512 - (size % 512)) % 512);
                continue;
            }
            if (longName != null) { name = longName; longName = null; }
            if (type == '0' || type == 0) {
                int slash = name.lastIndexOf('/');
                String leaf = rot13(slash >= 0 ? name.substring(slash + 1) : name);
                if (!leaf.isEmpty() && !leaf.equals(".") && !leaf.equals("..")
                        && !leaf.contains("/") && !leaf.endsWith(".plist")) {
                    if (leaf.equals("broker.hdr.asset") || leaf.endsWith(".hdr")) leaf = "broker.hdr";
                    try (OutputStream out = new FileOutputStream(new File(dest, leaf))) {
                        long rem = size;
                        while (rem > 0) {
                            int n = in.read(buf, 0, (int) Math.min(buf.length, rem));
                            if (n < 0) throw new EOFException();
                            out.write(buf, 0, n);
                            rem -= n;
                        }
                    }
                    size = 0;
                }
            }
            if (size > 0) skipFully(in, size);
            long origSize = parseOctal(h, 124, 12);
            skipFully(in, (512 - (origSize % 512)) % 512);
        }
    }

    private static String rot13(String s) {
        StringBuilder b = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c >= 'a' && c <= 'z') c = (char) ('a' + (c - 'a' + 13) % 26);
            else if (c >= 'A' && c <= 'Z') c = (char) ('A' + (c - 'A' + 13) % 26);
            b.append(c);
        }
        return b.toString();
    }

    private static long parseOctal(byte[] b, int off, int len) {
        if ((b[off] & 0x80) != 0) {
            long v = 0;
            for (int i = 1; i < len; i++) v = (v << 8) | (b[off + i] & 0xffL);
            return v;
        }
        long v = 0;
        for (int i = off; i < off + len; i++) {
            byte c = b[i];
            if (c == 0 || c == ' ') {
                if (v != 0) break;
                continue;
            }
            if (c >= '0' && c <= '7') v = (v << 3) | (c - '0');
        }
        return v;
    }

    private static long be64(byte[] b, int o) {
        long v = 0;
        for (int i = 0; i < 8; i++) v = (v << 8) | (b[o + i] & 0xffL);
        return v;
    }

    private static byte[] inflateAll(byte[] z) throws IOException {
        try (InputStream in = new InflaterInputStream(new ByteArrayInputStream(z), new Inflater())) {
            ByteArrayOutputStream b = new ByteArrayOutputStream();
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) b.write(buf, 0, n);
            return b.toByteArray();
        }
    }

    private static void readFully(InputStream in, byte[] b, int off, int len) throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(b, off + got, len - got);
            if (n < 0) throw new EOFException();
            got += n;
        }
    }

    private static void skipFully(InputStream in, long n) throws IOException {
        while (n > 0) {
            long s = in.skip(n);
            if (s > 0) {
                n -= s;
            } else {
                if (in.read() < 0) throw new EOFException();
                n--;
            }
        }
    }

    private static final class BoundedInput extends InputStream {
        private final InputStream in;
        private long rem;

        BoundedInput(InputStream in, long rem) {
            this.in = in;
            this.rem = rem;
        }

        @Override
        public int read() throws IOException {
            if (rem <= 0) return -1;
            int r = in.read();
            if (r >= 0) rem--;
            return r;
        }

        @Override
        public int read(byte[] b, int off, int len) throws IOException {
            if (rem <= 0) return -1;
            int n = in.read(b, off, (int) Math.min(len, rem));
            if (n > 0) rem -= n;
            return n;
        }

        void drain() throws IOException {
            skipFully(this, rem);
        }
    }

    static String digest(File f, String algorithm) throws IOException {
        MessageDigest md;
        try {
            md = MessageDigest.getInstance(algorithm);
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        try (InputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) md.update(buf, 0, n);
        }
        StringBuilder sb = new StringBuilder();
        for (byte b : md.digest()) sb.append(String.format("%02x", b));
        return sb.toString();
    }

    private Notification progress(String title, String text, int percent) {
        PendingIntent open = PendingIntent.getActivity(this, 0,
                new Intent(this, VoicesActivity.class), PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder b = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_sys_download)
                .setContentTitle(title)
                .setContentText(percent >= 0 ? text + ", " + percent + "%" : text)
                .setContentIntent(open)
                .setOngoing(true)
                .setOnlyAlertOnce(true);
        if (percent >= 0) b.setProgress(100, percent, false);
        else b.setProgress(0, 0, true);
        return b.build();
    }

    private void finished(String text) {
        nm.notify(doneIds.incrementAndGet(), new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_sys_download_done)
                .setContentTitle(text)
                .setAutoCancel(true)
                .setContentIntent(PendingIntent.getActivity(this, 0,
                        new Intent(this, VoicesActivity.class), PendingIntent.FLAG_IMMUTABLE))
                .build());
    }

    private void stopIfIdle() {
        if (pending.get() == 0) stopSelf();
    }
}
