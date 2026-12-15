/* outspoken_bridge.c -- Appletizer bridge (bridge.h) over outspoken-nvda's
 * 68000 Macintosh speech host (third_party/outspoken + third_party/musashi).
 *
 * Runs MacinTalk 1 (1984), MacinTalk 2 (1992), and MacinTalk Pro Spanish
 * (cami, 1996) as real unmodified 68000 code, streaming 16-bit PCM.
 */
#define _GNU_SOURCE
#include "bridge.h"
#include "osp_host.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OSP_RATE_MAC  22254   /* MacinTalk 1 & 2: 22254.55 Hz (0x56EE8BA3) */
#define OSP_RATE_PRO  22050   /* MacinTalk Pro Spanish (cami): 22050.00 Hz */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} biquad;

static void biquad_lp(biquad *q, double fs, double fc, double Q) {
    double w0 = 2.0 * M_PI * fc / fs;
    double c = cos(w0), s = sin(w0);
    double alpha = s / (2.0 * Q);
    double a0 = 1.0 + alpha;
    q->b0 = ((1.0 - c) * 0.5) / a0;
    q->b1 = (1.0 - c) / a0;
    q->b2 = ((1.0 - c) * 0.5) / a0;
    q->a1 = (-2.0 * c) / a0;
    q->a2 = (1.0 - alpha) / a0;
    q->z1 = 0.0;
    q->z2 = 0.0;
}

static inline double biquad_step(biquad *q, double x) {
    double y = q->b0 * x + q->z1;
    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    return y;
}

/* Emulate the classic Mac analog DAC reconstruction low-pass filter:
 * - MacinTalk 1 & 2 synthesize at 11127 Hz and 2x-upsample (ZOH/linear) to
 *   22254 Hz; a 2nd-order Butterworth at 5200 Hz removes the staircase imaging.
 * - MacinTalk Pro Spanish (cami) outputs 8-bit unsigned PCM at 22050 Hz whose
 *   quantization hiss sits above speech formants; a 4th-order Butterworth at
 *   4800 Hz (-24 dB/oct) cuts the high-frequency white noise without dulling speech.
 */
static void filter_pcm(int16_t *pcm, int n, biquad *stages, int nstages) {
    for (int i = 0; i < n; i++) {
        double v = (double)pcm[i];
        for (int s = 0; s < nstages; s++) v = biquad_step(&stages[s], v);
        if (v > 32767.0) v = 32767.0;
        else if (v < -32768.0) v = -32768.0;
        pcm[i] = (int16_t)lrint(v);
    }
}

struct atzb {
    char root[1024];
    char osp_id[128];
    char kind[32];
    char creator[32];
    int voice_id;
    int sample_rate;
    int base_wpm;  /* Engine's true native default WPM at Android 100% */
    int rate;      /* Android 50..400, 100 = neutral */
    int pitch;     /* Android 50..200, 100 = neutral */
    volatile int stopping;
    atz_log_cb log;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_open_root[1024];
static char g_open_id[128];
static char g_open_kind[32];
static char g_open_creator[32];
static int g_open_voice_id = 0;
static int g_open_count = 0;

static char *read_file_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) buf[n] = 0;
    return buf;
}

static void xml_tag(const char *xml, const char *name, char *out, size_t outlen) {
    char open[64], close_[64];
    snprintf(open, sizeof open, "<%s>", name);
    snprintf(close_, sizeof close_, "</%s>", name);
    out[0] = 0;
    const char *a = strstr(xml, open);
    if (!a) return;
    a += strlen(open);
    const char *b = strstr(a, close_);
    if (!b || b <= a) return;
    size_t n = (size_t)(b - a);
    if (n >= outlen) n = outlen - 1;
    memcpy(out, a, n);
    out[n] = 0;
}

typedef int (*sized_fn)(void *ctx, char *out, int cap);

static char *call_sized(sized_fn fn, void *ctx, int *out_len) {
    int cap = 4096;
    char *buf = NULL;
    for (;;) {
        char *grown = realloc(buf, (size_t)cap + 1);
        if (!grown) { free(buf); if (out_len) *out_len = -1; return NULL; }
        buf = grown;
        int n = fn(ctx, buf, cap);
        if (n < 0) { free(buf); if (out_len) *out_len = n; return NULL; }
        if (n <= cap) { buf[n] = 0; if (out_len) *out_len = n; return buf; }
        cap = n + 1;
    }
}

static int entry_cb(void *ctx, char *out, int cap) { return osp_catalogue_entry(*(int *)ctx, out, cap); }
static int manifest_cb(void *ctx, char *out, int cap) { return osp_catalogue_manifest(*(int *)ctx, out, cap); }
static int macroman_cb(void *ctx, char *out, int cap) {
    return osp_text_macroman((const char *)ctx, (unsigned char *)out, cap);
}

typedef struct { const unsigned char *text; int len; } translate_ctx;
static int translate_cb(void *ctx, char *out, int cap) {
    translate_ctx *t = ctx;
    return osp_engine_translate(t->text, t->len, (unsigned char *)out, cap);
}

static int tab_field(const char *line, int k, char *out, size_t cap) {
    const char *p = line;
    while (k-- > 0) {
        p = strchr(p, '\t');
        if (!p) return 0;
        p++;
    }
    size_t n = strcspn(p, "\t\n");
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

static int ensure_active_locked(atzb *b, char *err, size_t errlen) {
    if (g_open_id[0] && !strcmp(g_open_root, b->root) && !strcmp(g_open_id, b->osp_id)) {
        if (!b->kind[0]) snprintf(b->kind, sizeof b->kind, "%s", g_open_kind);
        if (!b->creator[0]) snprintf(b->creator, sizeof b->creator, "%s", g_open_creator);
        if (!b->voice_id) b->voice_id = g_open_voice_id;
        return 0;
    }

    /* Same engine family & not Pro -> fast voice switch without restarting 68k VM */
    if (g_open_id[0] && b->kind[0] && !strcmp(g_open_root, b->root)
            && !strcmp(g_open_kind, b->kind)
            && strcmp(b->kind, "gala") != 0 && strcmp(b->kind, "pro") != 0) {
        if (osp_engine_select(b->creator, b->voice_id)) {
            snprintf(g_open_id, sizeof g_open_id, "%s", b->osp_id);
            snprintf(g_open_creator, sizeof g_open_creator, "%s", b->creator);
            g_open_voice_id = b->voice_id;
            return 0;
        }
    }

    int n = osp_catalogue_scan(b->root);
    int found = -1;
    for (int i = 0; i < n && found < 0; i++) {
        int len = 0;
        char *line = call_sized(entry_cb, &i, &len);
        if (!line) continue;
        char id[128] = "";
        if (tab_field(line, 0, id, sizeof id) && !strcmp(id, b->osp_id)) {
            found = i;
            tab_field(line, 2, b->kind, sizeof b->kind);
            tab_field(line, 3, b->creator, sizeof b->creator);
            char vid[32] = "";
            tab_field(line, 4, vid, sizeof vid);
            b->voice_id = atoi(vid);
        }
        free(line);
    }
    if (found < 0) {
        if (err && errlen) snprintf(err, errlen, "outspoken: voice '%s' not found under %s (scanned %d)",
                                    b->osp_id, b->root, n);
        return -2;
    }

    int mlen = 0;
    char *manifest = call_sized(manifest_cb, &found, &mlen);
    if (!manifest) {
        if (err && errlen) snprintf(err, errlen, "outspoken: failed to build manifest for %s", b->osp_id);
        return -3;
    }
    int rc = osp_engine_open(manifest);
    free(manifest);
    if (rc != 0) {
        const char *why = osp_engine_error();
        if (err && errlen) snprintf(err, errlen, "outspoken: open %s failed (%d): %s",
                                    b->osp_id, rc, why ? why : "");
        g_open_id[0] = 0;
        g_open_kind[0] = 0;
        g_open_root[0] = 0;
        return rc < 0 ? rc : -4;
    }
    snprintf(g_open_root, sizeof g_open_root, "%s", b->root);
    snprintf(g_open_id, sizeof g_open_id, "%s", b->osp_id);
    snprintf(g_open_kind, sizeof g_open_kind, "%s", b->kind);
    snprintf(g_open_creator, sizeof g_open_creator, "%s", b->creator);
    g_open_voice_id = b->voice_id;
    return 0;
}

static void apply_prosody_locked(const atzb *b) {
    int rate = b->rate < 50 ? 50 : b->rate > 400 ? 400 : b->rate;
    int pitch = b->pitch < 50 ? 50 : b->pitch > 200 ? 200 : b->pitch;
    int pitch_adj = pitch >= 100 ? (pitch - 100) / 2 : (pitch - 100);
    if (pitch_adj < -50) pitch_adj = -50;
    if (pitch_adj > 50) pitch_adj = 50;

    /* Apply pitch, inflection, and volume via osp_apply_settings, then set the
     * speaking rate relative to the engine's actual native default WPM (150 for
     * MacinTalk 1 & 2, 175 for MacinTalk Pro Spanish) rather than NVDA's 232 WPM
     * midpoint. */
    osp_set_rate(50);
    osp_set_pitch(50);
    osp_set_inflection(50);
    osp_set_volume(100);
    osp_set_volume_offset(0);
    osp_engine_set_numbers(1);
    osp_apply_settings(0, pitch_adj);

    int wpm = (b->base_wpm * rate + 50) / 100;
    if (wpm < 60) wpm = 60;
    if (wpm > 900) wpm = 900;
    osp_engine_set_rate(wpm);
}

static char *utf16_to_utf8(const uint16_t *text, size_t len) {
    char *out = malloc(len * 3 + 1);
    if (!out) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        uint16_t c = text[i];
        if (c < 0x80) {
            out[n++] = (char)c;
        } else if (c < 0x800) {
            out[n++] = (char)(0xC0 | (c >> 6));
            out[n++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[n++] = (char)(0xE0 | (c >> 12));
            out[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[n++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[n] = 0;
    return out;
}

atzb *atzb_open(const char *voice_dir, const char *common_dir, int use_rules,
                atz_voice_info *info, atz_log_cb log, char *err, size_t errlen) {
    (void)use_rules;
    char hdr_path[1024];
    snprintf(hdr_path, sizeof hdr_path, "%s/broker.hdr", voice_dir);
    char *xml = read_file_text(hdr_path);
    if (!xml) {
        if (err && errlen) snprintf(err, errlen, "cannot read %s", hdr_path);
        return NULL;
    }

    atzb *b = calloc(1, sizeof *b);
    if (!b) { free(xml); return NULL; }
    b->rate = 100;
    b->pitch = 100;
    b->log = log;
    snprintf(b->root, sizeof b->root, "%s", common_dir && common_dir[0] ? common_dir : voice_dir);
    xml_tag(xml, "ospid", b->osp_id, sizeof b->osp_id);

    memset(info, 0, sizeof *info);
    xml_tag(xml, "voice", info->voice, sizeof info->voice);
    xml_tag(xml, "language", info->language, sizeof info->language);
    snprintf(info->model, sizeof info->model, "mt68k");
    free(xml);

    if (!b->osp_id[0]) {
        if (err && errlen) snprintf(err, errlen, "%s missing <ospid>", hdr_path);
        free(b);
        return NULL;
    }

    pthread_mutex_lock(&g_mu);
    int rc = ensure_active_locked(b, err, errlen);
    if (rc == 0) g_open_count++;
    pthread_mutex_unlock(&g_mu);

    if (rc != 0) {
        free(b);
        return NULL;
    }

    if (!strcmp(b->creator, "cami") || !strcmp(b->creator, "gala")) {
        b->sample_rate = OSP_RATE_PRO;
        b->base_wpm = 175;
    } else {
        b->sample_rate = OSP_RATE_MAC;
        b->base_wpm = 150;
    }
    info->sample_rate = b->sample_rate;
    return b;
}

int atzb_set_prosody(atzb *b, int rate, int pitch) {
    if (!b) return -1;
    b->rate = rate;
    b->pitch = pitch;
    return 0;
}

uint32_t atzb_speak(atzb *b, const uint16_t *text, size_t len,
                    atz_pcm_cb on_pcm, atz_word_cb on_word, void *user) {
    (void)on_word;
    if (!b || !len) return 0;

    char *utf8 = utf16_to_utf8(text, len);
    if (!utf8) return 1;

    pthread_mutex_lock(&g_mu);
    b->stopping = 0;

    char err[256] = "";
    int rc = ensure_active_locked(b, err, sizeof err);
    if (rc != 0) {
        if (b->log && err[0]) b->log(err);
        pthread_mutex_unlock(&g_mu);
        free(utf8);
        return (uint32_t)(-rc);
    }

    apply_prosody_locked(b);

    int mac_len = 0;
    char *mac = call_sized(macroman_cb, utf8, &mac_len);
    free(utf8);
    if (!mac) {
        pthread_mutex_unlock(&g_mu);
        return 1;
    }

    translate_ctx tctx = { (const unsigned char *)mac, mac_len };
    int prep_len = 0;
    char *prep = call_sized(translate_cb, &tctx, &prep_len);
    free(mac);
    if (!prep) {
        pthread_mutex_unlock(&g_mu);
        return 1;
    }

    int sr = osp_engine_speak_start((const unsigned char *)prep, prep_len);
    free(prep);
    if (sr < 0) {
        const char *why = osp_engine_error();
        if (b->log && why && why[0]) b->log(why);
        pthread_mutex_unlock(&g_mu);
        return (uint32_t)(-sr);
    }
    if (sr == 0) {
        biquad lpf[2];
        int nstages;
        if (!strcmp(b->creator, "cami") || !strcmp(b->creator, "gala")) {
            /* 4th-order Butterworth LP at 4800 Hz (Q1=0.5412, Q2=1.3066) */
            biquad_lp(&lpf[0], (double)b->sample_rate, 4800.0, 0.54119610);
            biquad_lp(&lpf[1], (double)b->sample_rate, 4800.0, 1.30656296);
            nstages = 2;
        } else {
            /* 2nd-order Butterworth LP at 5200 Hz (Q=0.7071) */
            biquad_lp(&lpf[0], (double)b->sample_rate, 5200.0, 0.70710678);
            nstages = 1;
        }

        unsigned char pcm8[4096];
        int16_t pcm16[4096];
        for (;;) {
            if (b->stopping) {
                osp_engine_cancel();
                break;
            }
            int n = osp_engine_pull(pcm8, (int)sizeof pcm8);
            if (n <= 0) break;
            osp_pcm_widen(pcm8, n, pcm16, (int)(sizeof pcm16 / sizeof pcm16[0]));
            filter_pcm(pcm16, n, lpf, nstages);
            if (on_pcm && on_pcm(user, pcm16, (size_t)n)) {
                b->stopping = 1;
                osp_engine_cancel();
                break;
            }
        }
    }

    pthread_mutex_unlock(&g_mu);
    return 0;
}

void atzb_stop(atzb *b) {
    if (!b) return;
    b->stopping = 1;
    osp_engine_stop();
}

void atzb_close(atzb *b) {
    if (!b) return;
    pthread_mutex_lock(&g_mu);
    if (g_open_count > 0) g_open_count--;
    if (g_open_count == 0) {
        osp_engine_close();
        g_open_id[0] = 0;
        g_open_kind[0] = 0;
        g_open_root[0] = 0;
    }
    pthread_mutex_unlock(&g_mu);
    free(b);
}
