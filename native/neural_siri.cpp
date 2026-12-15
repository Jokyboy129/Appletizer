/*
 * Apple iOS 13-15 Neural Siri TTS engine (Tacotron 2 + Subscale-2 WaveRNN)
 * with Nuance Vocalizer 5.2.4 (libve151.so be/featextract) frontend.
 *
 * Exports Appletizer's bridge.h C ABI (atzb_open / atzb_set_prosody /
 * atzb_speak / atzb_stop / atzb_close) for 24 kHz 16-bit mono PCM.
 *
 * Supports all 44 Neural Siri voices across compat=36..45 (both inner_product
 * w_f16_t and compat=36 rnn_arch encoder BiLSTMs) with ARM64 NEON FP16
 * acceleration (runtime HWCAP_ASIMDHP detection + ARMv8.0 NEON fallback).
 */

#include "bridge.h"
#ifdef __cplusplus
#define _Static_assert static_assert
#endif
#include "ve.h"
#ifdef __cplusplus
#undef _Static_assert
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#if defined(__linux__) || defined(__ANDROID__)
#include <sys/auxv.h>
#ifndef HWCAP_ASIMDHP
#define HWCAP_ASIMDHP (1UL << 10)
#endif
#endif
#endif

namespace {

/* ============================================================================
 * Logging & File Helpers
 * ========================================================================== */

static void default_log(const char *msg) {
    fprintf(stderr, "neuralsiri: %s\n", msg);
}

static void logf(atz_log_cb cb, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    (cb ? cb : default_log)(buf);
}

static bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    if (n < 0) { fclose(f); return false; }
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    if (n > 0 && fread(out.data(), 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        return false;
    }
    fclose(f);
    return true;
}

static bool read_file_str(const std::string &path, std::string &out) {
    std::vector<uint8_t> b;
    if (!read_file_bytes(path, b)) return false;
    out.assign((const char *)b.data(), b.size());
    return true;
}

static bool file_exists(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

/* ============================================================================
 * Minimal Self-Contained JSON Parser
 * ========================================================================== */

struct JVal {
    enum Type { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } type = J_NULL;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JVal> arr;
    std::map<std::string, JVal> obj;

    const JVal *get(const std::string &k) const {
        if (type != J_OBJ) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string str_or(const std::string &k, const std::string &def = "") const {
        const JVal *v = get(k);
        return (v && v->type == J_STR) ? v->str : def;
    }
    int64_t int_or(const std::string &k, int64_t def = -1) const {
        const JVal *v = get(k);
        return (v && v->type == J_NUM) ? (int64_t)llround(v->num) : def;
    }
    double num_or(const std::string &k, double def = 0.0) const {
        const JVal *v = get(k);
        return (v && v->type == J_NUM) ? v->num : def;
    }
};

struct JParser {
    const char *s;
    size_t n, p = 0;

    void skip() {
        while (p < n && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) p++;
    }
    bool parse_str(std::string &out) {
        if (p >= n || s[p] != '"') return false;
        p++;
        out.clear();
        while (p < n && s[p] != '"') {
            if (s[p] == '\\' && p + 1 < n) {
                p++;
                char c = s[p++];
                switch (c) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u':
                        if (p + 4 <= n) {
                            unsigned cp = 0;
                            for (int i = 0; i < 4; i++) {
                                char h = s[p++];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                            }
                            if (cp < 0x80) out.push_back((char)cp);
                            else if (cp < 0x800) {
                                out.push_back((char)(0xC0 | (cp >> 6)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            } else {
                                out.push_back((char)(0xE0 | (cp >> 12)));
                                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back((char)(0x80 | (cp & 0x3F)));
                            }
                        }
                        break;
                    default: out.push_back(c); break;
                }
            } else {
                out.push_back(s[p++]);
            }
        }
        if (p >= n || s[p] != '"') return false;
        p++;
        return true;
    }
    bool parse_val(JVal &v) {
        skip();
        if (p >= n) return false;
        char c = s[p];
        if (c == '"') {
            v.type = JVal::J_STR;
            return parse_str(v.str);
        }
        if (c == '{') {
            v.type = JVal::J_OBJ;
            p++;
            skip();
            if (p < n && s[p] == '}') { p++; return true; }
            while (p < n) {
                skip();
                if (p < n && s[p] == '}') { p++; return true; } /* allow trailing comma */
                std::string k;
                if (!parse_str(k)) return false;
                skip();
                if (p >= n || s[p] != ':') return false;
                p++;
                JVal elem;
                if (!parse_val(elem)) return false;
                v.obj[std::move(k)] = std::move(elem);
                skip();
                if (p < n && s[p] == ',') { p++; continue; }
                if (p < n && s[p] == '}') { p++; return true; }
                return false;
            }
            return false;
        }
        if (c == '[') {
            v.type = JVal::J_ARR;
            p++;
            skip();
            if (p < n && s[p] == ']') { p++; return true; }
            while (p < n) {
                skip();
                if (p < n && s[p] == ']') { p++; return true; }
                JVal elem;
                if (!parse_val(elem)) return false;
                v.arr.push_back(std::move(elem));
                skip();
                if (p < n && s[p] == ',') { p++; continue; }
                if (p < n && s[p] == ']') { p++; return true; }
                return false;
            }
            return false;
        }
        if (c == 't' && p + 4 <= n && memcmp(s + p, "true", 4) == 0) {
            v.type = JVal::J_BOOL; v.b = true; p += 4; return true;
        }
        if (c == 'f' && p + 5 <= n && memcmp(s + p, "false", 5) == 0) {
            v.type = JVal::J_BOOL; v.b = false; p += 5; return true;
        }
        if (c == 'n' && p + 4 <= n && memcmp(s + p, "null", 4) == 0) {
            v.type = JVal::J_NULL; p += 4; return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            char *end = nullptr;
            v.num = strtod(s + p, &end);
            if (!end || end == s + p) return false;
            v.type = JVal::J_NUM;
            p = (size_t)(end - s);
            return true;
        }
        return false;
    }
};

static bool parse_json(const std::string &text, JVal &out) {
    JParser jp{text.data(), text.size(), 0};
    return jp.parse_val(out);
}

/* ============================================================================
 * FP16 Conversion & ARM64 NEON Kernels
 * ========================================================================== */

#if defined(__aarch64__)
using f16_t = __fp16;
static inline float f16_to_f32(f16_t v) { return (float)v; }
static inline f16_t f32_to_f16(float v) { return (f16_t)v; }
#else
using f16_t = uint16_t;
static inline float f16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t bits;
    if (e == 0) {
        if (m == 0) bits = s;
        else {
            e = 113;
            while ((m & 0x400u) == 0) { m <<= 1; e--; }
            m &= 0x3FFu;
            bits = s | (e << 23) | (m << 13);
        }
    } else if (e == 31) {
        bits = s | 0x7F800000u | (m << 13);
    } else {
        bits = s | ((e + 112) << 23) | (m << 13);
    }
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static inline uint16_t f32_to_f16(float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    uint32_t s = (bits >> 16) & 0x8000u;
    int32_t e = (int32_t)((bits >> 23) & 0xFFu) - 112;
    uint32_t m = bits & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}
#endif

static bool g_has_fp16_neon = false;

static void detect_cpu_features() {
#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
    unsigned long hwcap = getauxval(AT_HWCAP);
    g_has_fp16_neon = (hwcap & HWCAP_ASIMDHP) != 0;
#endif
}

/* Fast accurate expf / sigmoid / tanh */
static inline float fast_expf(float x) {
    if (x < -20.0f) return 0.0f;
    if (x > 20.0f) x = 20.0f;
    /* Schraudolph-improved degree-4 minimax on [-ln2/2, ln2/2] */
    constexpr float LOG2E = 1.4426950408889634f;
    constexpr float LN2_HI = 0.693359375f;
    constexpr float LN2_LO = -2.12194440e-4f;
    float fx = floorf(x * LOG2E + 0.5f);
    int k = (int)fx;
    float r = (x - fx * LN2_HI) - fx * LN2_LO;
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * 0.04166667f)));
    uint32_t pow2 = (uint32_t)(k + 127) << 23;
    float scale;
    memcpy(&scale, &pow2, 4);
    return p * scale;
}

static inline float fast_sigmoid(float x) {
    return 1.0f / (1.0f + fast_expf(-x));
}

static inline float fast_tanh(float x) {
    if (x > 9.0f) return 1.0f;
    if (x < -9.0f) return -1.0f;
    float e2 = fast_expf(2.0f * x);
    return (e2 - 1.0f) / (e2 + 1.0f);
}

#if defined(__aarch64__)

/* ARMv8.2-A+FP16 4-row unrolled matvec: y[r0..r1) = W[r0..r1, 0..K) * x_f16 + bias */
#if defined(__clang__)
__attribute__((target("fp16")))
#else
__attribute__((target("arch=armv8.2-a+fp16")))
#endif
static void matvec_f16_fp16acc_range(const f16_t *W, const f16_t *x16, const float *bias,
                                     float *y, int r0, int r1, int K, bool relu) {
    int r = r0;
    for (; r + 4 <= r1; r += 4) {
        const f16_t *w0 = W + (size_t)(r + 0) * K;
        const f16_t *w1 = W + (size_t)(r + 1) * K;
        const f16_t *w2 = W + (size_t)(r + 2) * K;
        const f16_t *w3 = W + (size_t)(r + 3) * K;
        float32x4_t s0 = vdupq_n_f32(0.0f);
        float32x4_t s1 = vdupq_n_f32(0.0f);
        float32x4_t s2 = vdupq_n_f32(0.0f);
        float32x4_t s3 = vdupq_n_f32(0.0f);
        int k = 0;
        /* Accumulate in FP16 blocks of 64 elements, then fold into FP32 so K=2304 never loses precision */
        while (k + 64 <= K) {
            float16x8_t a0 = vdupq_n_f16((f16_t)0);
            float16x8_t a1 = vdupq_n_f16((f16_t)0);
            float16x8_t a2 = vdupq_n_f16((f16_t)0);
            float16x8_t a3 = vdupq_n_f16((f16_t)0);
            int kend = k + 64;
            for (; k < kend; k += 8) {
                float16x8_t xv = vld1q_f16(x16 + k);
                a0 = vfmaq_f16(a0, vld1q_f16(w0 + k), xv);
                a1 = vfmaq_f16(a1, vld1q_f16(w1 + k), xv);
                a2 = vfmaq_f16(a2, vld1q_f16(w2 + k), xv);
                a3 = vfmaq_f16(a3, vld1q_f16(w3 + k), xv);
            }
            s0 = vaddq_f32(s0, vaddq_f32(vcvt_f32_f16(vget_low_f16(a0)), vcvt_high_f32_f16(a0)));
            s1 = vaddq_f32(s1, vaddq_f32(vcvt_f32_f16(vget_low_f16(a1)), vcvt_high_f32_f16(a1)));
            s2 = vaddq_f32(s2, vaddq_f32(vcvt_f32_f16(vget_low_f16(a2)), vcvt_high_f32_f16(a2)));
            s3 = vaddq_f32(s3, vaddq_f32(vcvt_f32_f16(vget_low_f16(a3)), vcvt_high_f32_f16(a3)));
        }
        float16x8_t a0 = vdupq_n_f16((f16_t)0);
        float16x8_t a1 = vdupq_n_f16((f16_t)0);
        float16x8_t a2 = vdupq_n_f16((f16_t)0);
        float16x8_t a3 = vdupq_n_f16((f16_t)0);
        for (; k + 8 <= K; k += 8) {
            float16x8_t xv = vld1q_f16(x16 + k);
            a0 = vfmaq_f16(a0, vld1q_f16(w0 + k), xv);
            a1 = vfmaq_f16(a1, vld1q_f16(w1 + k), xv);
            a2 = vfmaq_f16(a2, vld1q_f16(w2 + k), xv);
            a3 = vfmaq_f16(a3, vld1q_f16(w3 + k), xv);
        }
        s0 = vaddq_f32(s0, vaddq_f32(vcvt_f32_f16(vget_low_f16(a0)), vcvt_high_f32_f16(a0)));
        s1 = vaddq_f32(s1, vaddq_f32(vcvt_f32_f16(vget_low_f16(a1)), vcvt_high_f32_f16(a1)));
        s2 = vaddq_f32(s2, vaddq_f32(vcvt_f32_f16(vget_low_f16(a2)), vcvt_high_f32_f16(a2)));
        s3 = vaddq_f32(s3, vaddq_f32(vcvt_f32_f16(vget_low_f16(a3)), vcvt_high_f32_f16(a3)));
        float v0 = vaddvq_f32(s0), v1 = vaddvq_f32(s1), v2 = vaddvq_f32(s2), v3 = vaddvq_f32(s3);
        for (; k < K; k++) {
            float xf = (float)x16[k];
            v0 += (float)w0[k] * xf;
            v1 += (float)w1[k] * xf;
            v2 += (float)w2[k] * xf;
            v3 += (float)w3[k] * xf;
        }
        if (bias) {
            v0 += bias[r + 0]; v1 += bias[r + 1]; v2 += bias[r + 2]; v3 += bias[r + 3];
        }
        if (relu) {
            if (v0 < 0.0f) v0 = 0.0f;
            if (v1 < 0.0f) v1 = 0.0f;
            if (v2 < 0.0f) v2 = 0.0f;
            if (v3 < 0.0f) v3 = 0.0f;
        }
        y[r + 0] = v0; y[r + 1] = v1; y[r + 2] = v2; y[r + 3] = v3;
    }
    for (; r < r1; r++) {
        const f16_t *w0 = W + (size_t)r * K;
        float32x4_t s0 = vdupq_n_f32(0.0f);
        int k = 0;
        for (; k + 8 <= K; k += 8) {
            float16x8_t p = vmulq_f16(vld1q_f16(w0 + k), vld1q_f16(x16 + k));
            s0 = vaddq_f32(s0, vaddq_f32(vcvt_f32_f16(vget_low_f16(p)), vcvt_high_f32_f16(p)));
        }
        float v = vaddvq_f32(s0);
        for (; k < K; k++) v += (float)w0[k] * (float)x16[k];
        if (bias) v += bias[r];
        if (relu && v < 0.0f) v = 0.0f;
        y[r] = v;
    }
}

/* ARMv8.0-A fallback: FP16 weights -> FP32 NEON FMA */
static void matvec_f16_fp32acc_range(const f16_t *W, const float *x, const float *bias,
                                     float *y, int r0, int r1, int K, bool relu) {
    int r = r0;
    for (; r + 4 <= r1; r += 4) {
        const f16_t *w0 = W + (size_t)(r + 0) * K;
        const f16_t *w1 = W + (size_t)(r + 1) * K;
        const f16_t *w2 = W + (size_t)(r + 2) * K;
        const f16_t *w3 = W + (size_t)(r + 3) * K;
        float32x4_t s0 = vdupq_n_f32(0.0f), s1 = vdupq_n_f32(0.0f);
        float32x4_t s2 = vdupq_n_f32(0.0f), s3 = vdupq_n_f32(0.0f);
        int k = 0;
        for (; k + 8 <= K; k += 8) {
            float32x4_t xl = vld1q_f32(x + k);
            float32x4_t xh = vld1q_f32(x + k + 4);
            float16x8_t h0 = vld1q_f16(w0 + k);
            s0 = vfmaq_f32(s0, vcvt_f32_f16(vget_low_f16(h0)), xl);
            s0 = vfmaq_f32(s0, vcvt_high_f32_f16(h0), xh);
            float16x8_t h1 = vld1q_f16(w1 + k);
            s1 = vfmaq_f32(s1, vcvt_f32_f16(vget_low_f16(h1)), xl);
            s1 = vfmaq_f32(s1, vcvt_high_f32_f16(h1), xh);
            float16x8_t h2 = vld1q_f16(w2 + k);
            s2 = vfmaq_f32(s2, vcvt_f32_f16(vget_low_f16(h2)), xl);
            s2 = vfmaq_f32(s2, vcvt_high_f32_f16(h2), xh);
            float16x8_t h3 = vld1q_f16(w3 + k);
            s3 = vfmaq_f32(s3, vcvt_f32_f16(vget_low_f16(h3)), xl);
            s3 = vfmaq_f32(s3, vcvt_high_f32_f16(h3), xh);
        }
        float v0 = vaddvq_f32(s0), v1 = vaddvq_f32(s1), v2 = vaddvq_f32(s2), v3 = vaddvq_f32(s3);
        for (; k < K; k++) {
            float xf = x[k];
            v0 += (float)w0[k] * xf; v1 += (float)w1[k] * xf;
            v2 += (float)w2[k] * xf; v3 += (float)w3[k] * xf;
        }
        if (bias) {
            v0 += bias[r + 0]; v1 += bias[r + 1]; v2 += bias[r + 2]; v3 += bias[r + 3];
        }
        if (relu) {
            if (v0 < 0.0f) v0 = 0.0f; if (v1 < 0.0f) v1 = 0.0f;
            if (v2 < 0.0f) v2 = 0.0f; if (v3 < 0.0f) v3 = 0.0f;
        }
        y[r + 0] = v0; y[r + 1] = v1; y[r + 2] = v2; y[r + 3] = v3;
    }
    for (; r < r1; r++) {
        const f16_t *w0 = W + (size_t)r * K;
        float v = 0.0f;
        for (int k = 0; k < K; k++) v += (float)w0[k] * x[k];
        if (bias) v += bias[r];
        if (relu && v < 0.0f) v = 0.0f;
        y[r] = v;
    }
}

#else

static void matvec_f16_fp32acc_range(const f16_t *W, const float *x, const float *bias,
                                     float *y, int r0, int r1, int K, bool relu) {
    for (int r = r0; r < r1; r++) {
        const f16_t *w0 = W + (size_t)r * K;
        float v = bias ? bias[r] : 0.0f;
        for (int k = 0; k < K; k++) v += f16_to_f32(w0[k]) * x[k];
        if (relu && v < 0.0f) v = 0.0f;
        y[r] = v;
    }
}

#endif

static inline void convert_f32_to_f16(const float *src, f16_t *dst, int n) {
    int i = 0;
#if defined(__aarch64__)
    for (; i + 4 <= n; i += 4) {
        vst1_f16(dst + i, vcvt_f16_f32(vld1q_f32(src + i)));
    }
#endif
    for (; i < n; i++) dst[i] = f32_to_f16(src[i]);
}

/* ============================================================================
 * Ultra-Low-Latency Spin-Wait Thread Pool for Big MatVecs
 * ========================================================================== */

struct MatvecJob {
    const f16_t *W = nullptr;
    const float *x = nullptr;
    const f16_t *x16 = nullptr;
    const float *bias = nullptr;
    float *y = nullptr;
    int M = 0;
    int K = 0;
    bool relu = false;
    bool use_f16acc = false;
};

struct WorkerPool {
    int n_threads = 1;
    std::vector<std::thread> threads;
    std::atomic<uint64_t> epoch{0};
    std::atomic<int> done_count{0};
    std::atomic<bool> quit{false};
    MatvecJob job;

    void init(int n) {
        n_threads = std::max(1, std::min(n, 4));
        for (int tid = 1; tid < n_threads; tid++) {
            threads.emplace_back([this, tid]() { worker_loop(tid); });
        }
    }

    ~WorkerPool() {
        quit.store(true, std::memory_order_release);
        epoch.fetch_add(1, std::memory_order_acq_rel);
        for (auto &t : threads) if (t.joinable()) t.join();
    }

    void run_slice(int tid) const {
        int chunk = (job.M + n_threads - 1) / n_threads;
        /* Align chunk to 4 rows for 4-row unrolled NEON kernel */
        chunk = (chunk + 3) & ~3;
        int r0 = tid * chunk;
        int r1 = std::min(job.M, r0 + chunk);
        if (r0 >= r1) return;
#if defined(__aarch64__)
        if (job.use_f16acc) {
            matvec_f16_fp16acc_range(job.W, job.x16, job.bias, job.y, r0, r1, job.K, job.relu);
            return;
        }
#endif
        matvec_f16_fp32acc_range(job.W, job.x, job.bias, job.y, r0, r1, job.K, job.relu);
    }

    void worker_loop(int tid) {
        uint64_t seen = 0;
        for (;;) {
            uint64_t cur = epoch.load(std::memory_order_acquire);
            int spins = 0;
            while (cur == seen) {
                if (quit.load(std::memory_order_relaxed)) return;
                if (++spins < 2000) {
#if defined(__aarch64__)
                    asm volatile("yield" ::: "memory");
#endif
                } else {
                    /* Sleep briefly when idle between utterances so we burn 0% battery */
                    struct timespec ts{0, 200000}; /* 0.2 ms */
                    nanosleep(&ts, nullptr);
                }
                cur = epoch.load(std::memory_order_acquire);
            }
            if (quit.load(std::memory_order_acquire)) return;
            seen = cur;
            run_slice(tid);
            done_count.fetch_add(1, std::memory_order_release);
        }
    }

    void matvec(const f16_t *W, const float *x, const float *bias, float *y,
                int M, int K, bool relu, f16_t *x16_scratch) {
        bool use_f16 = false;
#if defined(__aarch64__)
        if (g_has_fp16_neon && x16_scratch) {
            convert_f32_to_f16(x, x16_scratch, K);
            use_f16 = true;
        }
#else
        (void)x16_scratch;
#endif
        /* Single-thread fast path for small matrices (avoids barrier cost) */
        if (n_threads <= 1 || (int64_t)M * K < 200000) {
#if defined(__aarch64__)
            if (use_f16) {
                matvec_f16_fp16acc_range(W, x16_scratch, bias, y, 0, M, K, relu);
                return;
            }
#endif
            matvec_f16_fp32acc_range(W, x, bias, y, 0, M, K, relu);
            return;
        }
        job.W = W; job.x = x; job.x16 = x16_scratch;
        job.bias = bias; job.y = y; job.M = M; job.K = K;
        job.relu = relu; job.use_f16acc = use_f16;
        done_count.store(0, std::memory_order_release);
        epoch.fetch_add(1, std::memory_order_acq_rel);
        run_slice(0);
        int need = n_threads - 1;
        while (done_count.load(std::memory_order_acquire) < need) {
#if defined(__aarch64__)
            asm volatile("yield" ::: "memory");
#endif
        }
    }
};

/* ============================================================================
 * Espresso Blob Reader
 * ========================================================================== */

struct BlobMap {
    std::vector<uint8_t> data;
    std::unordered_map<uint64_t, std::pair<size_t, size_t>> index;

    bool load(const std::string &path) {
        if (!read_file_bytes(path, data)) return false;
        if (data.size() < 8) return false;
        uint64_t n = 0;
        memcpy(&n, data.data(), 8);
        size_t hdr_end = 8 + (size_t)n * 16;
        if (hdr_end > data.size()) return false;
        size_t off = hdr_end;
        index.clear();
        for (uint64_t i = 0; i < n; i++) {
            uint64_t bid = 0, bsz = 0;
            memcpy(&bid, data.data() + 8 + i * 16, 8);
            memcpy(&bsz, data.data() + 8 + i * 16 + 8, 8);
            if (off + bsz > data.size()) return false;
            index[bid] = {off, (size_t)bsz};
            off += (size_t)bsz;
        }
        return true;
    }

    const uint8_t *get(uint64_t bid, size_t *sz_out = nullptr) const {
        auto it = index.find(bid);
        if (it == index.end()) return nullptr;
        if (sz_out) *sz_out = it->second.second;
        return data.data() + it->second.first;
    }
};

static bool load_f32_vec(const BlobMap &bm, uint64_t bid, size_t count, std::vector<float> &out) {
    size_t sz = 0;
    const uint8_t *p = bm.get(bid, &sz);
    if (!p || sz != count * 4) return false;
    out.resize(count);
    memcpy(out.data(), p, sz);
    return true;
}

/* Load matrix as row-major [M, K] in f16_t */
static bool load_mat_f16(const BlobMap &bm, const JVal &layer, int M, int K, std::vector<f16_t> &out) {
    out.resize((size_t)M * K);
    const JVal *wobj = layer.get("weights");
    if (wobj && wobj->type == JVal::J_OBJ && wobj->get("w_f16_t")) {
        /* Stored [K, M] in FP16 -> transpose to [M, K] */
        uint64_t bid = (uint64_t)wobj->int_or("w_f16_t", -1);
        size_t sz = 0;
        const uint8_t *p = bm.get(bid, &sz);
        if (!p || sz != (size_t)M * K * 2) return false;
        const f16_t *src = (const f16_t *)p;
        for (int k = 0; k < K; k++) {
            for (int m = 0; m < M; m++) {
                out[(size_t)m * K + k] = src[(size_t)k * M + m];
            }
        }
        return true;
    }
    int64_t bf16 = layer.int_or("blob_weights_f16", -1);
    if (bf16 >= 0) {
        size_t sz = 0;
        const uint8_t *p = bm.get((uint64_t)bf16, &sz);
        if (!p || sz != (size_t)M * K * 2) return false;
        memcpy(out.data(), p, sz);
        return true;
    }
    int64_t bf32 = layer.int_or("blob_weights", -1);
    if (bf32 >= 0) {
        size_t sz = 0;
        const uint8_t *p = bm.get((uint64_t)bf32, &sz);
        if (!p || sz != (size_t)M * K * 4) return false;
        const float *src = (const float *)p;
        for (size_t i = 0; i < (size_t)M * K; i++) out[i] = f32_to_f16(src[i]);
        return true;
    }
    return false;
}

/* Load Conv1D weight [C, K, W] -> transposed to [C, W * K] row-major for fast matvec! */
static bool load_conv1d_f16(const BlobMap &bm, const JVal &layer, int C, int K, int W, std::vector<f16_t> &out) {
    out.resize((size_t)C * W * K);
    int64_t bf16 = layer.int_or("blob_weights_f16", -1);
    int64_t bf32 = layer.int_or("blob_weights", -1);
    if (bf16 >= 0) {
        size_t sz = 0;
        const uint8_t *p = bm.get((uint64_t)bf16, &sz);
        if (!p || sz != (size_t)C * K * W * 2) return false;
        const f16_t *src = (const f16_t *)p;
        /* src[c, k, w] -> dst[c, w, k] so sliding window [t-pad..t+pad, 0..K) is contiguous! */
        for (int c = 0; c < C; c++)
            for (int w = 0; w < W; w++)
                for (int k = 0; k < K; k++)
                    out[((size_t)c * W + w) * K + k] = src[((size_t)c * K + k) * W + w];
        return true;
    }
    if (bf32 >= 0) {
        size_t sz = 0;
        const uint8_t *p = bm.get((uint64_t)bf32, &sz);
        if (!p || sz != (size_t)C * K * W * 4) return false;
        const float *src = (const float *)p;
        for (int c = 0; c < C; c++)
            for (int w = 0; w < W; w++)
                for (int k = 0; k < K; k++)
                    out[((size_t)c * W + w) * K + k] = f32_to_f16(src[((size_t)c * K + k) * W + w]);
        return true;
    }
    return false;
}

/* ============================================================================
 * Tacotron 2 & WaveRNN Weight Structures
 * ========================================================================== */

struct ConvBN {
    int C = 0, K = 0, W = 0;
    std::vector<f16_t> weight; /* [C, W * K] */
    std::vector<float> bias;   /* [C] */
    std::vector<float> bn_mul; /* [C] */
    std::vector<float> bn_sub; /* [C] */
    bool has_w = false, has_b = false, has_m = false, has_s = false;
};

struct TacotronWeights {
    int vocab_size = 0;
    std::vector<float> emb; /* [vocab_size, 512] */

    ConvBN enc_conv[3];
    std::vector<f16_t> enc_fw_w, enc_bw_w; /* [2048, 1024] */
    std::vector<float> enc_fw_b, enc_bw_b; /* [2048] */

    std::vector<f16_t> att_mem_w;  /* [128, 1024] */
    std::vector<float> att_loc_c;  /* [32, 31] */
    std::vector<float> att_loc_b;  /* [32] */
    std::vector<f16_t> att_loc_w;  /* [128, 32] */

    std::vector<f16_t> pre1_w; std::vector<float> pre1_b; /* [256, 81] */
    std::vector<f16_t> pre2_w; std::vector<float> pre2_b; /* [256, 256] */
    std::vector<f16_t> dec_l0_w; std::vector<float> dec_l0_b; /* [4096, 2304] */
    std::vector<f16_t> dec_l1_w; std::vector<float> dec_l1_b; /* [4096, 2048] */
    std::vector<f16_t> att_q_w;  /* [128, 1024] */
    std::vector<f16_t> mel_w;  std::vector<float> mel_b;  /* [160, 1024] */
    std::vector<f16_t> stop_w; std::vector<float> stop_b; /* [2, 1024] */
    std::vector<float> att_b, att_v; /* [128] */
    float att_r = 0.0f;

    ConvBN post_conv[5];
    std::vector<f16_t> post_dense_w; /* [80, 512] */
    std::vector<float> post_dense_b; /* [80] */
    float clip_min = 0.1f, clip_max = 1.0f;

    bool load(const std::string &taco_dir, std::string &err) {
        /* 1. Embedding table from code.nitroir */
        std::vector<uint8_t> nitro;
        if (!read_file_bytes(taco_dir + "/code.nitroir", nitro)) {
            err = "cannot read tacotron16/code.nitroir";
            return false;
        }
        const char *ekey = "model_inference_embedding_read_";
        size_t ekey_len = strlen(ekey);
        auto it = std::search(nitro.begin(), nitro.end(), ekey, ekey + ekey_len);
        if (it == nitro.end()) { err = "embedding not found in code.nitroir"; return false; }
        size_t off = (size_t)(it - nitro.begin()) + ekey_len;
        if (off + 26 > nitro.size() || nitro[off] != 9 || nitro[off + 1] != 9) {
            err = "unexpected embedding tensor header in code.nitroir";
            return false;
        }
        uint64_t ndim = 0, s0 = 0, s1 = 0;
        memcpy(&ndim, nitro.data() + off + 2, 8);
        memcpy(&s0, nitro.data() + off + 10, 8);
        memcpy(&s1, nitro.data() + off + 18, 8);
        if (ndim != 2 || s1 != 512 || off + 26 + s0 * s1 * 4 > nitro.size()) {
            err = "bad embedding shape in code.nitroir";
            return false;
        }
        vocab_size = (int)s0;
        emb.resize((size_t)s0 * 512);
        memcpy(emb.data(), nitro.data() + off + 26, (size_t)s0 * 512 * 4);

        /* 2. Scan nespresso_function_0..15.mlmodelc */
        bool got_fw = false, got_bw = false, got_mem = false, got_loc_c = false;
        bool got_pre1 = false, got_pre2 = false, got_loc_w = false;
        bool got_l0 = false, got_l1 = false, got_q = false, got_mel = false, got_stop = false;
        bool got_att_b = false, got_att_v = false, got_att_r = false;
        bool got_post_d = false, got_post_b = false;

        for (int fi = 0; fi < 16; fi++) {
            std::string dir = taco_dir + "/_nespresso/nespresso_function_" + std::to_string(fi) + ".mlmodelc";
            std::string net_path = dir + "/model.espresso.net";
            if (!file_exists(net_path)) continue;
            std::string net_str;
            JVal net;
            BlobMap bm;
            if (!read_file_str(net_path, net_str) || !parse_json(net_str, net) ||
                !bm.load(dir + "/model.espresso.weights")) {
                err = "failed to load " + dir;
                return false;
            }
            const JVal *layers = net.get("layers");
            if (!layers || layers->type != JVal::J_ARR) continue;

            /* Build top -> layer map for constant lookup inside this subgraph */
            std::unordered_map<std::string, const JVal *> by_top;
            for (const auto &l : layers->arr) {
                std::string top = l.str_or("top");
                if (!top.empty()) by_top[top] = &l;
            }
            auto find_const_input = [&](const JVal &l, size_t expect_floats, std::vector<float> &out) -> bool {
                std::string bot = l.str_or("bottom");
                size_t start = 0;
                while (start <= bot.size()) {
                    size_t comma = bot.find(',', start);
                    std::string tok = (comma == std::string::npos) ? bot.substr(start) : bot.substr(start, comma - start);
                    auto tit = by_top.find(tok);
                    if (tit != by_top.end() && tit->second->str_or("type") == "load_constant") {
                        int64_t cbid = tit->second->int_or("constant_blob", -1);
                        if (cbid >= 0 && load_f32_vec(bm, (uint64_t)cbid, expect_floats, out)) return true;
                    }
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
                return false;
            };

            for (const auto &l : layers->arr) {
                std::string t = l.str_or("type");
                std::string nm = l.str_or("name");

                /* Encoder Conv1D 1..3 */
                for (int ci = 0; ci < 3; ci++) {
                    std::string tag = "enc_conv1d_" + std::to_string(ci + 1) + "__";
                    if (nm.find(tag) == std::string::npos) continue;
                    ConvBN &cb = enc_conv[ci];
                    if (t == "convolution") {
                        cb.C = 512; cb.K = 512; cb.W = 5;
                        cb.has_w = load_conv1d_f16(bm, l, 512, 512, 5, cb.weight);
                    } else if (t == "load_constant") {
                        int64_t bid = l.int_or("constant_blob", -1);
                        if (bid < 0) continue;
                        if (nm.find("bias__read") != std::string::npos) cb.has_b = load_f32_vec(bm, (uint64_t)bid, 512, cb.bias);
                        else if (nm.find("batchnorm__mul") != std::string::npos) cb.has_m = load_f32_vec(bm, (uint64_t)bid, 512, cb.bn_mul);
                        else if (nm.find("batchnorm__sub") != std::string::npos) cb.has_s = load_f32_vec(bm, (uint64_t)bid, 512, cb.bn_sub);
                    }
                }

                /* Postnet Conv1D 1..5 */
                for (int ci = 0; ci < 5; ci++) {
                    std::string tag = "dec_conv1d_" + std::to_string(ci + 1) + "__";
                    if (nm.find(tag) == std::string::npos) continue;
                    ConvBN &cb = post_conv[ci];
                    int cin = (ci == 0) ? 80 : 512;
                    if (t == "convolution") {
                        cb.C = 512; cb.K = cin; cb.W = 5;
                        cb.has_w = load_conv1d_f16(bm, l, 512, cin, 5, cb.weight);
                    } else if (t == "load_constant") {
                        int64_t bid = l.int_or("constant_blob", -1);
                        if (bid < 0) continue;
                        if (nm.find("bias__read") != std::string::npos) cb.has_b = load_f32_vec(bm, (uint64_t)bid, 512, cb.bias);
                        else if (nm.find("batchnorm__mul") != std::string::npos) cb.has_m = load_f32_vec(bm, (uint64_t)bid, 512, cb.bn_mul);
                        else if (nm.find("batchnorm__sub") != std::string::npos) cb.has_s = load_f32_vec(bm, (uint64_t)bid, 512, cb.bn_sub);
                    }
                }

                /* Encoder BiLSTM (compat 37..45 inner_product) */
                if (t == "inner_product" && nm.find("encoder_birnn") != std::string::npos && nm.find("lstm_cell") != std::string::npos) {
                    bool is_fw = nm.find("__fw__") != std::string::npos;
                    bool is_bw = nm.find("__bw__") != std::string::npos;
                    int64_t bbid = l.int_or("blob_biases", -1);
                    if (is_fw && bbid >= 0) {
                        got_fw = load_mat_f16(bm, l, 2048, 1024, enc_fw_w) && load_f32_vec(bm, (uint64_t)bbid, 2048, enc_fw_b);
                    } else if (is_bw && bbid >= 0) {
                        got_bw = load_mat_f16(bm, l, 2048, 1024, enc_bw_w) && load_f32_vec(bm, (uint64_t)bbid, 2048, enc_bw_b);
                    }
                }
                /* Encoder BiLSTM (compat 36 rnn_arch: CoreML gate order i,f,o,g -> i,j,f,o) */
                if (t == "rnn_arch" && nm.find("encoder_birnn") != std::string::npos) {
                    bool is_fw = nm.find("__fw__") != std::string::npos;
                    bool is_bw = nm.find("__bw__") != std::string::npos;
                    const JVal *wo = l.get("weights");
                    if ((is_fw || is_bw) && wo) {
                        int64_t bwh = wo->int_or("W_h", -1), bwx = wo->int_or("W_x", -1), bb = wo->int_or("b", -1);
                        std::vector<float> wx, wh, bv;
                        if (bwh >= 0 && bwx >= 0 && bb >= 0 &&
                            load_f32_vec(bm, (uint64_t)bwx, 2048 * 512, wx) &&
                            load_f32_vec(bm, (uint64_t)bwh, 2048 * 512, wh) &&
                            load_f32_vec(bm, (uint64_t)bb, 2048, bv)) {
                            auto &dst_w = is_fw ? enc_fw_w : enc_bw_w;
                            auto &dst_b = is_fw ? enc_fw_b : enc_bw_b;
                            dst_w.resize(2048 * 1024);
                            dst_b.resize(2048);
                            /* CoreML [0=i, 1=f, 2=o, 3=g] -> our [0=i, 1=j(g), 2=f, 3=o] */
                            const int src_g[4] = {0, 3, 1, 2};
                            for (int dg = 0; dg < 4; dg++) {
                                int sg = src_g[dg];
                                for (int h = 0; h < 512; h++) {
                                    int dr = dg * 512 + h;
                                    int sr = sg * 512 + h;
                                    dst_b[dr] = bv[sr];
                                    for (int k = 0; k < 512; k++) {
                                        dst_w[(size_t)dr * 1024 + k] = f32_to_f16(wx[(size_t)sr * 512 + k]);
                                        dst_w[(size_t)dr * 1024 + 512 + k] = f32_to_f16(wh[(size_t)sr * 512 + k]);
                                    }
                                }
                            }
                            if (is_fw) got_fw = true; else got_bw = true;
                        }
                    }
                }

                /* Attention memory layer */
                if (t == "inner_product" && nm.find("memory_layer__Tensordot__MatMul") != std::string::npos) {
                    got_mem = load_mat_f16(bm, l, 128, 1024, att_mem_w);
                }

                /* Attention location conv (32 x 1 x 31) */
                if (t == "convolution" && nm.find("location_features_convolution") != std::string::npos) {
                    int64_t bf16 = l.int_or("blob_weights_f16", -1);
                    int64_t bf32 = l.int_or("blob_weights", -1);
                    size_t sz = 0;
                    if (bf16 >= 0) {
                        const uint8_t *p = bm.get((uint64_t)bf16, &sz);
                        if (p && sz == 32 * 31 * 2) {
                            att_loc_c.resize(32 * 31);
                            const f16_t *h = (const f16_t *)p;
                            for (int i = 0; i < 32 * 31; i++) att_loc_c[i] = f16_to_f32(h[i]);
                            got_loc_c = true;
                        }
                    } else if (bf32 >= 0) {
                        got_loc_c = load_f32_vec(bm, (uint64_t)bf32, 32 * 31, att_loc_c);
                    }
                }
                if (t == "elementwise" && nm.find("location_features_convolution__BiasAdd") != std::string::npos) {
                    find_const_input(l, 32, att_loc_b);
                }

                /* Decoder step inner_products */
                if (t == "inner_product") {
                    int64_t bbid = l.int_or("blob_biases", -1);
                    if (nm.find("decoder_prenet__dense_1") != std::string::npos && bbid >= 0) {
                        got_pre1 = load_mat_f16(bm, l, 256, 81, pre1_w) && load_f32_vec(bm, (uint64_t)bbid, 256, pre1_b);
                    } else if (nm.find("decoder_prenet__dense_2") != std::string::npos && bbid >= 0) {
                        got_pre2 = load_mat_f16(bm, l, 256, 256, pre2_w) && load_f32_vec(bm, (uint64_t)bbid, 256, pre2_b);
                    } else if (nm.find("location_features_layer__Tensordot__MatMul") != std::string::npos) {
                        got_loc_w = load_mat_f16(bm, l, 128, 32, att_loc_w);
                    } else if (nm.find("decoder_LSTM_1") != std::string::npos && bbid >= 0) {
                        got_l0 = load_mat_f16(bm, l, 4096, 2304, dec_l0_w) && load_f32_vec(bm, (uint64_t)bbid, 4096, dec_l0_b);
                    } else if (nm.find("decoder_LSTM_2") != std::string::npos && bbid >= 0) {
                        got_l1 = load_mat_f16(bm, l, 4096, 2048, dec_l1_w) && load_f32_vec(bm, (uint64_t)bbid, 4096, dec_l1_b);
                    } else if (nm.find("Location_Sensitive_Attention__query_layer__MatMul") != std::string::npos) {
                        got_q = load_mat_f16(bm, l, 128, 1024, att_q_w);
                    } else if (nm.find("projection_linear_transform") != std::string::npos && bbid >= 0) {
                        got_mel = load_mat_f16(bm, l, 160, 1024, mel_w) && load_f32_vec(bm, (uint64_t)bbid, 160, mel_b);
                    } else if (nm.find("projection_stop_token_projection") != std::string::npos && bbid >= 0) {
                        got_stop = load_mat_f16(bm, l, 2, 1024, stop_w) && load_f32_vec(bm, (uint64_t)bbid, 2, stop_b);
                    } else if (nm.find("decoder_conv__dense__Tensordot__MatMul") != std::string::npos) {
                        got_post_d = load_mat_f16(bm, l, 80, 512, post_dense_w);
                    }
                }

                /* Attention constants & Postnet dense bias / clip */
                if (t == "elementwise") {
                    if (nm.find("Location_Sensitive_Attention__add_2") != std::string::npos) {
                        got_att_b = find_const_input(l, 128, att_b);
                    } else if (nm.find("Location_Sensitive_Attention__mul") != std::string::npos) {
                        got_att_v = find_const_input(l, 128, att_v);
                    } else if (nm.find("Location_Sensitive_Attention__add_3") != std::string::npos) {
                        std::vector<float> tmp;
                        if (find_const_input(l, 1, tmp)) { att_r = tmp[0]; got_att_r = true; }
                    }
                }
                if (t == "load_constant") {
                    int64_t bid = l.int_or("constant_blob", -1);
                    if (bid >= 0) {
                        if (nm.find("decoder_conv__dense__bias__read") != std::string::npos) {
                            got_post_b = load_f32_vec(bm, (uint64_t)bid, 80, post_dense_b);
                        } else if (nm.find("clip_by_value__Minimum__y") != std::string::npos) {
                            std::vector<float> tmp;
                            if (load_f32_vec(bm, (uint64_t)bid, 1, tmp)) clip_max = tmp[0];
                        } else if (nm.find("clip_by_value__y") != std::string::npos) {
                            std::vector<float> tmp;
                            if (load_f32_vec(bm, (uint64_t)bid, 1, tmp)) clip_min = tmp[0];
                        }
                    }
                }
            }
        }

        for (int i = 0; i < 3; i++) {
            if (!enc_conv[i].has_w || !enc_conv[i].has_b || !enc_conv[i].has_m || !enc_conv[i].has_s) {
                err = "missing encoder conv " + std::to_string(i + 1);
                return false;
            }
        }
        for (int i = 0; i < 5; i++) {
            if (!post_conv[i].has_w || !post_conv[i].has_b || !post_conv[i].has_m || !post_conv[i].has_s) {
                err = "missing postnet conv " + std::to_string(i + 1);
                return false;
            }
        }
        if (!got_fw || !got_bw || !got_mem || !got_loc_c || att_loc_b.size() != 32 ||
            !got_pre1 || !got_pre2 || !got_loc_w || !got_l0 || !got_l1 || !got_q ||
            !got_mel || !got_stop || !got_att_b || !got_att_v || !got_att_r ||
            !got_post_d || !got_post_b) {
            err = "incomplete Tacotron16 weights";
            return false;
        }
        return true;
    }
};

struct WaveRNNWeights {
    std::vector<f16_t> W0; std::vector<float> b0; /* [1344, 80] */
    std::vector<float> W1_f;                      /* [1344] */
    std::vector<f16_t> W2; std::vector<float> b2; /* [1344, 448] */
    std::vector<f16_t> W3; std::vector<float> b3; /* [224, 224] */
    std::vector<f16_t> W4; std::vector<float> b4; /* [256, 224] */
    std::vector<float> s22;                       /* [672] */
    std::vector<f16_t> W5; std::vector<float> b5; /* [224, 224] */
    std::vector<f16_t> W6; std::vector<float> b6; /* [256, 224] */

    float ulaw_lut[256];
    float gumbel_lut[4096];

    bool load(const std::string &wpath, std::string &err) {
        BlobMap bm;
        if (!bm.load(wpath)) { err = "cannot read WaveRNN weights: " + wpath; return false; }
        auto load_f16 = [&](uint64_t bid, size_t n, std::vector<f16_t> &dst) -> bool {
            size_t sz = 0;
            const uint8_t *p = bm.get(bid, &sz);
            if (!p || sz != n * 2) return false;
            dst.resize(n);
            memcpy(dst.data(), p, sz);
            return true;
        };
        std::vector<f16_t> W1_raw;
        if (!load_f32_vec(bm, 1, 1344, b0) || !load_f16(3, 1344 * 80, W0) ||
            !load_f16(5, 1344 * 2, W1_raw) || !load_f32_vec(bm, 7, 1344, b2) ||
            !load_f16(9, 1344 * 448, W2) || !load_f32_vec(bm, 11, 224, b3) ||
            !load_f16(13, 224 * 224, W3) || !load_f32_vec(bm, 15, 256, b4) ||
            !load_f16(17, 256 * 224, W4) || !load_f32_vec(bm, 19, 672, s22) ||
            !load_f32_vec(bm, 21, 224, b5) || !load_f16(23, 224 * 224, W5) ||
            !load_f32_vec(bm, 25, 256, b6) || !load_f16(27, 256 * 224, W6)) {
            err = "bad WaveRNN weight blobs";
            return false;
        }
        W1_f.resize(1344);
        for (int i = 0; i < 1344; i++) W1_f[i] = f16_to_f32(W1_raw[i * 2]);

        /* Precompute 8-bit u-law decode LUT */
        for (int i = 0; i < 256; i++) {
            float y = (float)i * (2.0f / 255.0f) - 1.0f;
            float sgn = y >= 0.0f ? 1.0f : -1.0f;
            ulaw_lut[i] = sgn * (1.0f / 255.0f) * (powf(256.0f, fabsf(y)) - 1.0f);
        }
        /* Precompute Gumbel(0, 1) noise LUT with Apple's eps=0.01 */
        for (int i = 0; i < 4096; i++) {
            double u = 0.01 + 0.98 * ((double)i + 0.5) / 4096.0;
            gumbel_lut[i] = (float)(-log(-log(u)));
        }
        return true;
    }
};

/* ============================================================================
 * Vocalizer 5.2.4 (libve151.so be/featextract) Frontend Bridge
 * ========================================================================== */

struct VeDataClass {
    std::string dirs[2];
    int ndirs = 0;
    int skip_user_rules = 0;
};

static int ve_resolve(const VeDataClass *dc, const char *name, char *out, size_t outlen) {
    char file[512];
    size_t n = 0;
    int dot = 0;
    for (const char *p = name; *p && n < sizeof file - 5; p++) {
        if (*p == '.') dot = 1;
        file[n++] = (*p == '/') ? '_' : *p;
    }
    file[n] = 0;
    if (!dot) strcat(file, ".dat");
    if (dc->skip_user_rules && strstr(file, "user_rules")) return 0;
    for (int i = 0; i < dc->ndirs; i++) {
        struct stat st;
        snprintf(out, outlen, "%s/%s", dc->dirs[i].c_str(), file);
        if (stat(out, &st) == 0) return 1;
    }
    return 0;
}

static void *ve_h_alloc(void *, uint32_t s) { return malloc(s); }
static void *ve_h_calloc(void *, uint32_t n, uint32_t s) { return calloc(n, s); }
static void *ve_h_realloc(void *, void *p, uint32_t s) { return realloc(p, s); }
static void ve_h_free(void *, void *p) { free(p); }
static const ve_heap_if g_ve_heap = { ve_h_alloc, ve_h_calloc, ve_h_realloc, ve_h_free };

static ve_err ve_cs_open(void *, void *, void **o) {
    auto *m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    if (!m) return VE_E_NOMEM;
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    *o = m;
    return VE_OK;
}
static ve_err ve_cs_close(void *cs) {
    if (cs) { pthread_mutex_destroy((pthread_mutex_t *)cs); free(cs); }
    return VE_OK;
}
static ve_err ve_cs_enter(void *cs) { return (cs && pthread_mutex_lock((pthread_mutex_t *)cs)) ? VE_E_SYSTEM : VE_OK; }
static ve_err ve_cs_leave(void *cs) { return (cs && pthread_mutex_unlock((pthread_mutex_t *)cs)) ? VE_E_SYSTEM : VE_OK; }
static const ve_critsec_if g_ve_cs = { ve_cs_open, ve_cs_close, ve_cs_enter, ve_cs_leave };

static ve_err ve_st_open(void *dcp, void *, const char *name, const char *mode, void **out) {
    char path[1024];
    if (!name || !mode || !out) return VE_E_ARG;
    if (!ve_resolve((const VeDataClass *)dcp, name, path, sizeof path)) return VE_E_NOTFOUND;
    FILE *f = fopen(path, mode);
    if (!f) return VE_E_OPEN;
    *out = f;
    return VE_OK;
}
static ve_err ve_st_close(void *s) { return (!s || fclose((FILE *)s)) ? VE_E_CLOSE : VE_OK; }
static uint32_t ve_st_read(void *b, uint32_t sz, uint32_t c, void *s) { return s ? (uint32_t)fread(b, sz, c, (FILE *)s) : 0; }
static ve_err ve_st_seek(void *s, uint32_t off, uint32_t orig, uint32_t back) {
    if (!s) return VE_E_ARG;
    long o = (back == (uint32_t)-1) ? -(long)off : (long)off;
    int w = (orig == VE_SEEK_CUR) ? SEEK_CUR : (orig == VE_SEEK_END) ? SEEK_END : SEEK_SET;
    return fseek((FILE *)s, o, w) ? VE_E_SEEK : VE_OK;
}
static uint32_t ve_st_size(void *s) {
    struct stat st;
    if (!s || fstat(fileno((FILE *)s), &st)) return 0;
    return (uint32_t)st.st_size;
}
static ve_err ve_st_err(void *s) { return (!s || ferror((FILE *)s)) ? VE_E_STREAM : VE_OK; }
static uint32_t ve_st_write(const void *b, uint32_t sz, uint32_t c, void *s) { return s ? (uint32_t)fwrite(b, sz, c, (FILE *)s) : 0; }
static const ve_stream_if g_ve_stream = { ve_st_open, ve_st_close, ve_st_read, ve_st_seek, ve_st_size, ve_st_err, ve_st_write };

struct VeMapping { const uint8_t *base; size_t size; };
static ve_err ve_mp_open(void *dcp, void *, const char *name, void **out) {
    char path[1024];
    if (!name || !out) return VE_E_ARG;
    if (!ve_resolve((const VeDataClass *)dcp, name, path, sizeof path)) return VE_E_NOTFOUND;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return VE_E_OPEN;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return VE_E_OPEN; }
    void *p = st.st_size > 0 ? mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : nullptr;
    close(fd);
    if (st.st_size > 0 && p == MAP_FAILED) return VE_E_OPEN;
    auto *m = (VeMapping *)malloc(sizeof(VeMapping));
    m->base = (const uint8_t *)p;
    m->size = (size_t)st.st_size;
    *out = m;
    return VE_OK;
}
static ve_err ve_mp_close(void *mp) {
    auto *m = (VeMapping *)mp;
    if (!m) return VE_E_ARG;
    if (m->base) munmap((void *)m->base, m->size);
    free(m);
    return VE_OK;
}
static ve_err ve_mp_map(void *mp, uint32_t off, uint32_t *bytes, const void **data) {
    auto *m = (VeMapping *)mp;
    if (!m || !data) return VE_E_ARG;
    if (off > m->size) { *data = nullptr; return VE_OK; }
    size_t av = m->size - off;
    *data = m->base + off;
    if (bytes) *bytes = (*bytes == 0 || *bytes > av) ? (uint32_t)av : *bytes;
    return VE_OK;
}
static ve_err ve_mp_unmap(void *, const void *) { return VE_OK; }
static ve_err ve_mp_freeze(void *) { return VE_OK; }
static const ve_mapping_if g_ve_map = { ve_mp_open, ve_mp_close, ve_mp_map, ve_mp_unmap, ve_mp_freeze };

struct Sentence {
    std::vector<int> phone_ids;
    std::vector<std::pair<uint32_t, uint32_t>> words; /* (utf16_start, utf16_end) */
};

struct FeCollector {
    const std::unordered_map<std::string, int> *phone_map = nullptr;
    std::string word_bnd = "#";
    std::string end_period = ".";
    std::string eos = "~";
    int pause_thresh = 200;
    const uint16_t *src_u16 = nullptr;
    size_t src_len = 0;

    std::vector<uint8_t> buf;
    std::vector<ve_mark> marks;
    std::vector<Sentence> sentences;

    int lookup(const std::string &sym) const {
        auto it = phone_map->find(sym);
        return it == phone_map->end() ? -1 : it->second;
    }

    void process_records(const uint8_t *recs, uint32_t nrec, const ve_mark *mk, uint32_t nmk) {
        if (nrec == 0) return;
        Sentence s;
        uint32_t sent_start = 0, sent_len = 0;
        for (uint32_t i = 0; i < nmk; i++) {
            if (mk[i].type == 1) { /* sentence mark (already in UTF-16 code units) */
                sent_start = mk[i].src_pos;
                sent_len = mk[i].src_len;
            } else if (mk[i].type == VE_MRK_WORD) {
                uint32_t ws = mk[i].src_pos;
                uint32_t we = ws + mk[i].src_len;
                if (we > src_len) we = (uint32_t)src_len;
                if (ws < we) s.words.push_back({ws, we});
            }
        }

        int id_bnd = lookup(word_bnd);
        int id_comma = lookup(",");
        bool has_any_phone = false;
        bool last_was_sep = true;
        int sent_type = 1;

        for (uint32_t i = 0; i < nrec; i++) {
            const uint8_t *r = recs + (size_t)i * 348;
            uint8_t bnd = r[0];
            uint8_t ph = r[1];
            if (r[0x11] != 0) sent_type = r[0x11];

            if (ph == 35 /* '#' sil/nsil */) {
                if (has_any_phone && i + 1 < nrec) {
                    uint16_t pause_ms = 0;
                    memcpy(&pause_ms, r + 0x2c, 2);
                    if (pause_ms >= pause_thresh && id_comma >= 0 && !last_was_sep) {
                        s.phone_ids.push_back(id_comma);
                        last_was_sep = true;
                    }
                }
                continue;
            }

            if (bnd != 0 && has_any_phone && !last_was_sep && id_bnd >= 0) {
                s.phone_ids.push_back(id_bnd);
                last_was_sep = true;
            }

            std::string sym;
            if (ph == 63 /* '?' glottal stop in L&H+ */) {
                sym = "$";
            } else if (ph >= 33 && ph < 127) {
                sym.push_back((char)ph);
            } else {
                sym = std::to_string((unsigned)ph);
            }
            int pid = lookup(sym);
            if (pid < 0 && ph == 63) pid = lookup("?");
            if (pid >= 0) {
                s.phone_ids.push_back(pid);
                has_any_phone = true;
                last_was_sep = false;
            }
        }

        if (!has_any_phone) return;

        /* Determine sentence-ending punctuation from source text or sent_type */
        std::string end_sym = (sent_type == 2) ? "?" : end_period;
        if (src_u16 && sent_len > 0) {
            size_t end_pos = std::min(src_len, (size_t)(sent_start + sent_len));
            while (end_pos > sent_start) {
                uint16_t ch = src_u16[end_pos - 1];
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
                    ch == '"' || ch == '\'' || ch == ')' || ch == ']' || ch == 0x201D || ch == 0x00BB) {
                    end_pos--;
                } else break;
            }
            if (end_pos > sent_start) {
                uint16_t ch = src_u16[end_pos - 1];
                if (ch == '?' || ch == '!' || ch == '.' || ch == ',' || ch == ':' || ch == ';') {
                    std::string cand(1, (char)ch);
                    if (lookup(cand) >= 0) end_sym = cand;
                }
            }
        }
        int id_end = lookup(end_sym);
        if (id_end < 0) id_end = lookup(end_period);
        if (id_end >= 0) s.phone_ids.push_back(id_end);
        int id_eos = lookup(eos);
        if (id_eos >= 0) s.phone_ids.push_back(id_eos);

        /* If very long (> 160 phones), split at commas or word boundaries so Tacotron stays aligned */
        if (s.phone_ids.size() <= 160) {
            sentences.push_back(std::move(s));
        } else {
            size_t cur = 0;
            while (cur < s.phone_ids.size()) {
                size_t limit = std::min(s.phone_ids.size(), cur + 120);
                size_t split = limit;
                if (limit < s.phone_ids.size()) {
                    for (size_t k = limit; k > cur + 40; k--) {
                        if (s.phone_ids[k] == id_comma) { split = k + 1; break; }
                    }
                    if (split == limit) {
                        for (size_t k = limit; k > cur + 40; k--) {
                            if (s.phone_ids[k] == id_bnd) { split = k; break; }
                        }
                    }
                }
                Sentence sub;
                sub.phone_ids.assign(s.phone_ids.begin() + cur, s.phone_ids.begin() + split);
                if (cur == 0) sub.words = s.words;
                if (split < s.phone_ids.size()) {
                    if (id_comma >= 0 && (sub.phone_ids.empty() || sub.phone_ids.back() != id_comma))
                        sub.phone_ids.push_back(id_comma);
                    if (id_eos >= 0) sub.phone_ids.push_back(id_eos);
                }
                if (!sub.phone_ids.empty()) sentences.push_back(std::move(sub));
                cur = split;
                while (cur < s.phone_ids.size() && s.phone_ids[cur] == id_bnd) cur++;
            }
        }
    }
};

static ve_err ve_on_notify(ve_handle, void *user, ve_callback_msg *msg) {
    auto *col = (FeCollector *)user;
    if (!col || !msg) return VE_OK;
    if (msg->message == VE_MSG_OUTBUFREQ && msg->param) {
        auto *od = (ve_outdata *)msg->param;
        if (col->buf.size() < 262144) col->buf.resize(262144);
        if (col->marks.size() < 2048) col->marks.resize(2048);
        od->pcm = col->buf.data();
        od->pcm_bytes = (uint32_t)col->buf.size();
        od->mark_list = col->marks.data();
        od->marks = (uint32_t)(col->marks.size() * sizeof(ve_mark));
    } else if (msg->message == VE_MSG_OUTBUFDONE && msg->param) {
        auto *od = (ve_outdata *)msg->param;
        uint32_t nrec = od->pcm_bytes / 348;
        if (nrec > 0 && od->pcm) {
            col->process_records((const uint8_t *)od->pcm, nrec, od->mark_list, od->marks);
        }
    }
    return VE_OK;
}

static std::string extract_xml_tag(const std::string &xml, const std::string &tag) {
    std::string open_t = "<" + tag + ">";
    std::string close_t = "</" + tag + ">";
    size_t a = xml.find(open_t);
    if (a == std::string::npos) return "";
    a += open_t.size();
    size_t b = xml.find(close_t, a);
    if (b == std::string::npos) return "";
    return xml.substr(a, b - a);
}

/* ============================================================================
 * Engine Instance (atzb)
 * ========================================================================== */

struct NeuralSiriEngine {
    atz_log_cb log = default_log;
    TacotronWeights taco;
    WaveRNNWeights wrnn;
    WorkerPool pool;

    std::unordered_map<std::string, int> phone_map;
    std::string word_bnd = "#";
    std::string end_period = ".";
    std::string eos = "~";
    int pause_thresh = 200;

    /* Vocalizer 5.2.4 frontend (libve151.so) */
    void *ve_dl = nullptr;
    __typeof__(ve_ttsInitialize) *ve_init = nullptr;
    __typeof__(ve_ttsUnInitialize) *ve_uninit = nullptr;
    __typeof__(ve_ttsOpen) *ve_open = nullptr;
    __typeof__(ve_ttsClose) *ve_close = nullptr;
    __typeof__(ve_ttsSetParamList) *ve_setp = nullptr;
    __typeof__(ve_ttsSetOutDevice) *ve_setdev = nullptr;
    __typeof__(ve_ttsProcessText2Speech) *ve_speak = nullptr;
    __typeof__(ve_ttsResourceLoad) *ve_load_res = nullptr;
    __typeof__(ve_ttsStop) *ve_stop = nullptr;
    VeDataClass dc;
    std::string patched_broker;
    ve_handle ve_speech{nullptr, 0};
    ve_handle ve_inst{nullptr, 0};
    bool ve_ready = false;

    std::atomic<int> rate{100};
    std::atomic<int> pitch{100};
    std::atomic<bool> stop_flag{false};

    /* Scratch buffers for Tacotron & WaveRNN */
    std::vector<f16_t> x16_buf;
    uint32_t rng_state = 0x12345678u;

    ~NeuralSiriEngine() {
        if (ve_ready) {
            if (ve_inst.data && ve_close) ve_close(ve_inst);
            if (ve_speech.data && ve_uninit) ve_uninit(ve_speech);
        }
        /* Intentionally keep libve151.so loaded (same lifecycle as engine.c) */
    }

    inline uint32_t xorshift32() {
        uint32_t x = rng_state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return rng_state = x;
    }

    /* Conv1D (same padding) + bias + optional ReLU/Tanh + BN(mul, sub) */
    void run_conv_bn(const ConvBN &cb, const std::vector<float> &in, int T,
                     std::vector<float> &out, int act_mode /* 0=none, 1=relu, 2=tanh */) {
        int K = cb.K, C = cb.C, W = cb.W;
        int pad = W / 2;
        int WK = W * K;
        out.resize((size_t)T * C);
        std::vector<float> win(WK);
        for (int t = 0; t < T; t++) {
            for (int j = 0; j < W; j++) {
                int s = t + j - pad;
                if (s < 0 || s >= T) {
                    memset(win.data() + j * K, 0, (size_t)K * sizeof(float));
                } else {
                    memcpy(win.data() + j * K, in.data() + (size_t)s * K, (size_t)K * sizeof(float));
                }
            }
            float *y = out.data() + (size_t)t * C;
            pool.matvec(cb.weight.data(), win.data(), cb.bias.data(), y, C, WK, false, x16_buf.data());
            const float *bm = cb.bn_mul.data();
            const float *bs = cb.bn_sub.data();
            if (act_mode == 1) {
                for (int c = 0; c < C; c++) {
                    float v = y[c] > 0.0f ? y[c] : 0.0f;
                    y[c] = v * bm[c] + bs[c];
                }
            } else if (act_mode == 2) {
                for (int c = 0; c < C; c++) {
                    y[c] = fast_tanh(y[c]) * bm[c] + bs[c];
                }
            } else {
                for (int c = 0; c < C; c++) {
                    y[c] = y[c] * bm[c] + bs[c];
                }
            }
        }
    }

    /* Run Tacotron 2 on a single sentence -> postnet mel [L, 80] */
    int run_tacotron(const std::vector<int> &ids, std::vector<float> &mel_post_out) {
        int T = (int)ids.size();
        if (T <= 0) return 0;

        /* 1. Embedding lookup */
        std::vector<float> buf_a((size_t)T * 512), buf_b;
        for (int t = 0; t < T; t++) {
            int id = (ids[t] >= 0 && ids[t] < taco.vocab_size) ? ids[t] : 0;
            memcpy(buf_a.data() + (size_t)t * 512, taco.emb.data() + (size_t)id * 512, 512 * sizeof(float));
        }

        /* 2. 3 x Encoder Conv1D + BN */
        run_conv_bn(taco.enc_conv[0], buf_a, T, buf_b, 1);
        if (stop_flag.load(std::memory_order_relaxed)) return 0;
        run_conv_bn(taco.enc_conv[1], buf_b, T, buf_a, 1);
        if (stop_flag.load(std::memory_order_relaxed)) return 0;
        run_conv_bn(taco.enc_conv[2], buf_a, T, buf_b, 0);
        if (stop_flag.load(std::memory_order_relaxed)) return 0;

        /* 3. Encoder BiLSTM */
        std::vector<float> memory((size_t)T * 1024);
        std::vector<float> lstm_in(1024), gates(2048);
        std::vector<float> c_st(512), h_st(512);

        /* Forward */
        std::fill(c_st.begin(), c_st.end(), 0.0f);
        std::fill(h_st.begin(), h_st.end(), 0.0f);
        for (int t = 0; t < T; t++) {
            memcpy(lstm_in.data(), buf_b.data() + (size_t)t * 512, 512 * sizeof(float));
            memcpy(lstm_in.data() + 512, h_st.data(), 512 * sizeof(float));
            pool.matvec(taco.enc_fw_w.data(), lstm_in.data(), taco.enc_fw_b.data(),
                        gates.data(), 2048, 1024, false, x16_buf.data());
            for (int k = 0; k < 512; k++) {
                float ig = fast_sigmoid(gates[k]);
                float jg = fast_tanh(gates[512 + k]);
                float fg = fast_sigmoid(gates[1024 + k] + 1.0f);
                float og = fast_sigmoid(gates[1536 + k]);
                c_st[k] = fg * c_st[k] + ig * jg;
                h_st[k] = og * fast_tanh(c_st[k]);
            }
            memcpy(memory.data() + (size_t)t * 1024, h_st.data(), 512 * sizeof(float));
        }

        /* Backward */
        std::fill(c_st.begin(), c_st.end(), 0.0f);
        std::fill(h_st.begin(), h_st.end(), 0.0f);
        for (int t = T - 1; t >= 0; t--) {
            memcpy(lstm_in.data(), buf_b.data() + (size_t)t * 512, 512 * sizeof(float));
            memcpy(lstm_in.data() + 512, h_st.data(), 512 * sizeof(float));
            pool.matvec(taco.enc_bw_w.data(), lstm_in.data(), taco.enc_bw_b.data(),
                        gates.data(), 2048, 1024, false, x16_buf.data());
            for (int k = 0; k < 512; k++) {
                float ig = fast_sigmoid(gates[k]);
                float jg = fast_tanh(gates[512 + k]);
                float fg = fast_sigmoid(gates[1024 + k] + 1.0f);
                float og = fast_sigmoid(gates[1536 + k]);
                c_st[k] = fg * c_st[k] + ig * jg;
                h_st[k] = og * fast_tanh(c_st[k]);
            }
            memcpy(memory.data() + (size_t)t * 1024 + 512, h_st.data(), 512 * sizeof(float));
        }
        if (stop_flag.load(std::memory_order_relaxed)) return 0;

        /* 4. Attention keys = memory @ att_mem_w.T [T, 128] */
        std::vector<float> keys((size_t)T * 128);
        for (int t = 0; t < T; t++) {
            pool.matvec(taco.att_mem_w.data(), memory.data() + (size_t)t * 1024, nullptr,
                        keys.data() + (size_t)t * 128, 128, 1024, false, x16_buf.data());
        }

        /* 5. Autoregressive Decoder with Stepwise Monotonic Attention */
        std::vector<float> c0(1024, 0.0f), h0(1024, 0.0f), c1(1024, 0.0f), h1(1024, 0.0f);
        std::vector<float> context(1024, 0.0f);
        float prev_frame[81] = {0};
        std::vector<float> alpha(T, 0.0f), alpha_next(T, 0.0f);
        alpha[0] = 1.0f;

        std::vector<float> loc_feat((size_t)T * 32), loc_proj((size_t)T * 128);
        float p1[256], p2[256], q[128], mels2[160], stops2[2], out162[162];
        std::vector<float> in0(2304), g0(4096), h0_new(1024);
        std::vector<float> in1(2048), g1(4096), h1_new(1024);

        int max_steps = std::min(600, std::max(60, T * 10));
        std::vector<float> mel_pre;
        mel_pre.reserve((size_t)T * 6 * 80);

        int stall_count = 0;
        int last_peak = 0;

        for (int step = 0; step < max_steps; step++) {
            if (stop_flag.load(std::memory_order_relaxed)) return 0;

            /* Location conv1d (k=31, pad=15) on alpha [T] -> [T, 32] */
            for (int t = 0; t < T; t++) {
                float *dst = loc_feat.data() + (size_t)t * 32;
                int j0 = std::max(0, 15 - t);
                int j1 = std::min(31, 15 + T - t);
                for (int c = 0; c < 32; c++) {
                    const float *wc = taco.att_loc_c.data() + c * 31;
                    float sum = taco.att_loc_b[c];
                    for (int j = j0; j < j1; j++) sum += wc[j] * alpha[t + j - 15];
                    dst[c] = sum;
                }
                pool.matvec(taco.att_loc_w.data(), dst, nullptr,
                            loc_proj.data() + (size_t)t * 128, 128, 32, false, x16_buf.data());
            }

            /* Prenet */
            pool.matvec(taco.pre1_w.data(), prev_frame, taco.pre1_b.data(), p1, 256, 81, true, x16_buf.data());
            pool.matvec(taco.pre2_w.data(), p1, taco.pre2_b.data(), p2, 256, 256, true, x16_buf.data());

            /* Decoder LSTM 0 (zoneout 0.9 / 0.1) */
            memcpy(in0.data(), p2, 256 * sizeof(float));
            memcpy(in0.data() + 256, context.data(), 1024 * sizeof(float));
            memcpy(in0.data() + 1280, h0.data(), 1024 * sizeof(float));
            pool.matvec(taco.dec_l0_w.data(), in0.data(), taco.dec_l0_b.data(),
                        g0.data(), 4096, 2304, false, x16_buf.data());
            for (int k = 0; k < 1024; k++) {
                float ig = fast_sigmoid(g0[k]);
                float jg = fast_tanh(g0[1024 + k]);
                float fg = fast_sigmoid(g0[2048 + k] + 1.0f);
                float og = fast_sigmoid(g0[3072 + k]);
                float cn = fg * c0[k] + ig * jg;
                float hn = og * fast_tanh(cn);
                h0_new[k] = hn;
                c0[k] = 0.9f * cn + 0.1f * c0[k];
                h0[k] = 0.9f * hn + 0.1f * h0[k];
            }

            /* Decoder LSTM 1 (zoneout 0.9 / 0.1) */
            memcpy(in1.data(), h0_new.data(), 1024 * sizeof(float));
            memcpy(in1.data() + 1024, h1.data(), 1024 * sizeof(float));
            pool.matvec(taco.dec_l1_w.data(), in1.data(), taco.dec_l1_b.data(),
                        g1.data(), 4096, 2048, false, x16_buf.data());
            for (int k = 0; k < 1024; k++) {
                float ig = fast_sigmoid(g1[k]);
                float jg = fast_tanh(g1[1024 + k]);
                float fg = fast_sigmoid(g1[2048 + k] + 1.0f);
                float og = fast_sigmoid(g1[3072 + k]);
                float cn = fg * c1[k] + ig * jg;
                float hn = og * fast_tanh(cn);
                h1_new[k] = hn;
                c1[k] = 0.9f * cn + 0.1f * c1[k];
                h1[k] = 0.9f * hn + 0.1f * h1[k];
            }

            /* Mel + Stop projections (exact Apple Reshape([2, 81]) -> Split([80, 1])) */
            pool.matvec(taco.mel_w.data(), h1_new.data(), taco.mel_b.data(), mels2, 160, 1024, false, x16_buf.data());
            pool.matvec(taco.stop_w.data(), h1_new.data(), taco.stop_b.data(), stops2, 2, 1024, false, x16_buf.data());
            stops2[0] = fast_sigmoid(stops2[0]);
            stops2[1] = fast_sigmoid(stops2[1]);
            memcpy(out162, mels2, 160 * sizeof(float));
            out162[160] = stops2[0];
            out162[161] = stops2[1];

            size_t base = mel_pre.size();
            mel_pre.resize(base + 160);
            memcpy(mel_pre.data() + base, out162, 80 * sizeof(float));
            memcpy(mel_pre.data() + base + 80, out162 + 81, 80 * sizeof(float));
            memcpy(prev_frame, out162 + 81, 81 * sizeof(float));

            /* Stepwise Monotonic Attention */
            pool.matvec(taco.att_q_w.data(), h1_new.data(), nullptr, q, 128, 1024, false, x16_buf.data());
            const float *av = taco.att_v.data();
            const float *ab = taco.att_b.data();
            float prev_move = 0.0f;
            int peak = 0;
            float peak_val = -1.0f;
            for (int t = 0; t < T; t++) {
                const float *kt = keys.data() + (size_t)t * 128;
                const float *lt = loc_proj.data() + (size_t)t * 128;
                float e = taco.att_r;
                for (int d = 0; d < 128; d++) {
                    e += av[d] * fast_tanh(kt[d] + q[d] + lt[d] + ab[d]);
                }
                float p = fast_sigmoid(e);
                float a_stay = alpha[t] * p;
                float a_cur = a_stay + prev_move;
                prev_move = alpha[t] * (1.0f - p);
                alpha_next[t] = a_cur;
                if (a_cur > peak_val) { peak_val = a_cur; peak = t; }
            }
            alpha.swap(alpha_next);

            /* Context = alpha @ memory */
            std::fill(context.begin(), context.end(), 0.0f);
            for (int t = 0; t < T; t++) {
                float a = alpha[t];
                if (a < 1e-6f) continue;
                const float *mt = memory.data() + (size_t)t * 1024;
                float *cx = context.data();
                int k = 0;
#if defined(__aarch64__)
                float32x4_t va = vdupq_n_f32(a);
                for (; k + 4 <= 1024; k += 4) {
                    vst1q_f32(cx + k, vfmaq_f32(vld1q_f32(cx + k), vld1q_f32(mt + k), va));
                }
#endif
                for (; k < 1024; k++) cx[k] += a * mt[k];
            }

            if (stops2[1] > 0.9f) break;
            /* Stall safeguard (1000 ms = 50 steps at same phoneme) */
            if (peak == last_peak && peak < T - 1) {
                if (++stall_count > 60) break;
            } else {
                stall_count = 0;
                last_peak = peak;
            }
        }

        int L = (int)(mel_pre.size() / 80);
        if (L <= 0 || stop_flag.load(std::memory_order_relaxed)) return 0;

        /* 6. Postnet (5 x Conv1D + Dense + Clip) */
        std::vector<float> pa, pb;
        run_conv_bn(taco.post_conv[0], mel_pre, L, pa, 2);
        run_conv_bn(taco.post_conv[1], pa, L, pb, 2);
        run_conv_bn(taco.post_conv[2], pb, L, pa, 2);
        run_conv_bn(taco.post_conv[3], pa, L, pb, 2);
        run_conv_bn(taco.post_conv[4], pb, L, pa, 0);
        if (stop_flag.load(std::memory_order_relaxed)) return 0;

        mel_post_out.resize((size_t)L * 80);
        float res[80];
        for (int t = 0; t < L; t++) {
            pool.matvec(taco.post_dense_w.data(), pa.data() + (size_t)t * 512,
                        taco.post_dense_b.data(), res, 80, 512, false, x16_buf.data());
            const float *mp = mel_pre.data() + (size_t)t * 80;
            float *mo = mel_post_out.data() + (size_t)t * 80;
            for (int c = 0; c < 80; c++) {
                float v = mp[c] + res[c];
                if (v < taco.clip_min) v = taco.clip_min;
                if (v > taco.clip_max) v = taco.clip_max;
                mo[c] = v;
            }
        }
        return L;
    }

    /* Resample mel spectrogram along time axis for rate control (50..400, 100 = 1.0x) */
    static int resample_mel(const std::vector<float> &in, int L, int rate_pct, std::vector<float> &out) {
        if (L <= 1 || rate_pct == 100) {
            out = in;
            return L;
        }
        float speed = std::max(0.5f, std::min(4.0f, (float)rate_pct / 100.0f));
        int L2 = std::max(1, (int)lroundf((float)L / speed));
        out.resize((size_t)L2 * 80);
        for (int i = 0; i < L2; i++) {
            float pos = (L2 > 1) ? ((float)i * (float)(L - 1) / (float)(L2 - 1)) : 0.0f;
            int i0 = (int)pos;
            int i1 = std::min(L - 1, i0 + 1);
            float f = pos - (float)i0;
            const float *a = in.data() + (size_t)i0 * 80;
            const float *b = in.data() + (size_t)i1 * 80;
            float *d = out.data() + (size_t)i * 80;
            for (int c = 0; c < 80; c++) d[c] = a[c] + f * (b[c] - a[c]);
        }
        return L2;
    }

    inline int gumbel_sample_256(const float *logits) {
        int best = 0;
        float best_v = -1e30f;
        const float *glut = wrnn.gumbel_lut;
        for (int i = 0; i < 256; i++) {
            float v = logits[i] + glut[xorshift32() & 4095u];
            if (v > best_v) { best_v = v; best = i; }
        }
        return best;
    }

    static inline void gru_224(float *h, const float *R, const float *I) {
        /* Gate order verified exact against wavernn_sub2_unroll_120: [z, r, n] */
        const float *rz = R, *rr = R + 224, *rn = R + 448;
        const float *iz = I, *ir = I + 224, *in_ = I + 448;
        for (int k = 0; k < 224; k++) {
            float z = fast_sigmoid(rz[k] + iz[k]);
            float r = fast_sigmoid(rr[k] + ir[k]);
            float n = fast_tanh(r * rn[k] + in_[k]);
            h[k] = z * h[k] + (1.0f - z) * n;
        }
    }

    /* Stream WaveRNN frame-by-frame with Apple alpha=0.86 de-emphasis */
    bool run_wavernn_streaming(const std::vector<float> &mel, int L,
                               atz_pcm_cb on_pcm, void *user, uint32_t &total_samples) {
        alignas(16) float h[448] = {0};
        alignas(16) float pre[1344], I[1344], R[1344], I_fine[672];
        alignas(16) float mlp_h[224], logits[256];
        int16_t pcm_chunk[480]; /* 2 frames = 20 ms */
        int chunk_pos = 0;

        float prev_f_scaled = 0.0f;
        float deemph_state = 0.0f;
        float dc_x_prev = 0.0f, dc_y_prev = 0.0f;
        constexpr float DEEMPH_ALPHA = 0.86f;
        constexpr float SCALE_GAIN = 29000.0f; /* clean headroom after 0.86 de-emphasis */

        const float *W1_f = wrnn.W1_f.data();
        const float *s22 = wrnn.s22.data();

        for (int fi = 0; fi < L; fi++) {
            if (stop_flag.load(std::memory_order_relaxed)) return false;

            /* Precompute mel projection once per 10 ms frame (120 steps) */
            pool.matvec(wrnn.W0.data(), mel.data() + (size_t)fi * 80, wrnn.b0.data(),
                        pre, 1344, 80, false, x16_buf.data());

            for (int step = 0; step < 120; step++) {
                /* I = pre + prev_f_scaled * W1_f */
                {
                    int k = 0;
#if defined(__aarch64__)
                    float32x4_t vf = vdupq_n_f32(prev_f_scaled);
                    for (; k + 4 <= 1344; k += 4) {
                        vst1q_f32(I + k, vfmaq_f32(vld1q_f32(pre + k), vld1q_f32(W1_f + k), vf));
                    }
#endif
                    for (; k < 1344; k++) I[k] = pre[k] + prev_f_scaled * W1_f[k];
                }

                /* R = W2 @ h + b2 (602K MACs — biggest op in WaveRNN!) */
                pool.matvec(wrnn.W2.data(), h, wrnn.b2.data(), R, 1344, 448, false, x16_buf.data());

                /* Coarse GRU (even sample 2t) */
                gru_224(h, R, I);
                pool.matvec(wrnn.W3.data(), h, wrnn.b3.data(), mlp_h, 224, 224, true, x16_buf.data());
                pool.matvec(wrnn.W4.data(), mlp_h, wrnn.b4.data(), logits, 256, 224, false, x16_buf.data());
                int c_idx = gumbel_sample_256(logits);
                float c_scaled = (float)c_idx * (2.0f / 255.0f) - 1.0f;

                /* Fine GRU (odd sample 2t+1, conditioned on coarse) */
                {
                    const float *I_hi = I + 672;
                    int k = 0;
#if defined(__aarch64__)
                    float32x4_t vc = vdupq_n_f32(c_scaled);
                    for (; k + 4 <= 672; k += 4) {
                        vst1q_f32(I_fine + k, vfmaq_f32(vld1q_f32(I_hi + k), vld1q_f32(s22 + k), vc));
                    }
#endif
                    for (; k < 672; k++) I_fine[k] = I_hi[k] + c_scaled * s22[k];
                }
                gru_224(h + 224, R + 672, I_fine);
                pool.matvec(wrnn.W5.data(), h + 224, wrnn.b5.data(), mlp_h, 224, 224, true, x16_buf.data());
                pool.matvec(wrnn.W6.data(), mlp_h, wrnn.b6.data(), logits, 256, 224, false, x16_buf.data());
                int f_idx = gumbel_sample_256(logits);
                prev_f_scaled = (float)f_idx * (2.0f / 255.0f) - 1.0f;

                /* Decode u-law -> Apple 0.86 de-emphasis -> gentle DC blocker -> PCM16 */
                float raw2[2] = { wrnn.ulaw_lut[c_idx], wrnn.ulaw_lut[f_idx] };
                for (int s = 0; s < 2; s++) {
                    deemph_state = raw2[s] + DEEMPH_ALPHA * deemph_state;
                    float y = deemph_state - dc_x_prev + 0.995f * dc_y_prev;
                    dc_x_prev = deemph_state;
                    dc_y_prev = y;
                    float scaled = y * SCALE_GAIN;
                    if (scaled > 32767.0f) scaled = 32767.0f;
                    else if (scaled < -32768.0f) scaled = -32768.0f;
                    pcm_chunk[chunk_pos++] = (int16_t)scaled;
                }
            }

            if (chunk_pos >= 480) {
                total_samples += (uint32_t)chunk_pos;
                if (on_pcm && on_pcm(user, pcm_chunk, (size_t)chunk_pos) != 0) return false;
                chunk_pos = 0;
            }
        }
        if (chunk_pos > 0) {
            total_samples += (uint32_t)chunk_pos;
            if (on_pcm && on_pcm(user, pcm_chunk, (size_t)chunk_pos) != 0) return false;
        }
        return true;
    }

    bool init_frontend(const std::string &voice_dir, const char *common_dir, int use_rules,
                       atz_voice_info *info, std::string &err) {
        std::string broker;
        if (!read_file_str(voice_dir + "/broker.hdr", broker)) {
            err = "cannot read broker.hdr";
            return false;
        }
        std::string lang = extract_xml_tag(broker, "language");
        std::string voice = extract_xml_tag(broker, "voice");
        std::string model = extract_xml_tag(broker, "voicemodel");
        if (lang.empty() || voice.empty()) {
            err = "missing language/voice in broker.hdr";
            return false;
        }
        if (info) {
            memset(info, 0, sizeof *info);
            snprintf(info->language, sizeof info->language, "%s", lang.c_str());
            snprintf(info->voice, sizeof info->voice, "%s", voice.c_str());
            snprintf(info->model, sizeof info->model, "%s", model.empty() ? "neural" : model.c_str());
            info->sample_rate = 24000;
        }

        /* Patch broker.hdr so libve151.so runs pure Vocalizer frontend -> be/featextract */
        patched_broker = broker;
        auto replace_first = [&](const std::string &from, const std::string &to) -> bool {
            size_t pos = patched_broker.find(from);
            if (pos != std::string::npos) {
                patched_broker.replace(pos, from.size(), to);
                return true;
            }
            return false;
        };
        if (!replace_first("<COMPONENT>monogryph/featextract</COMPONENT>", "<COMPONENT>be/featextract</COMPONENT>") &&
            patched_broker.find("<COMPONENT>be/featextract</COMPONENT>") == std::string::npos) {
            replace_first("</COMPONENTS>", "  <COMPONENT>be/featextract</COMPONENT>\n  </COMPONENTS>");
        }
        replace_first("/48/", "/22/");
        replace_first("<frequencyhz>48000</frequencyhz>", "<frequencyhz>22050</frequencyhz>");
        size_t mt0 = patched_broker.find("<audiooutputmimetype>");
        size_t mt1 = patched_broker.find("</audiooutputmimetype>");
        if (mt0 != std::string::npos && mt1 != std::string::npos && mt1 > mt0) {
            patched_broker.replace(mt0, mt1 - mt0, "<audiooutputmimetype>application/x-realspeak-feat-vector");
        }

        /* Find libve151.so: first by bare name (Android APK linker namespace), then next to us */
        ve_dl = dlopen("libve151.so", RTLD_NOW | RTLD_LOCAL);
        if (!ve_dl) {
            Dl_info dli{};
            if (dladdr((void *)&atzb_open, &dli) && dli.dli_fname) {
                std::string self_path(dli.dli_fname);
                size_t sl = self_path.find_last_of('/');
                if (sl != std::string::npos) {
                    std::string sibling = self_path.substr(0, sl + 1) + "libve151.so";
                    ve_dl = dlopen(sibling.c_str(), RTLD_NOW | RTLD_LOCAL);
                }
            }
        }
        if (!ve_dl) {
            err = std::string("dlopen(libve151.so) failed: ") + (dlerror() ? dlerror() : "unknown");
            return false;
        }

        ve_init     = (__typeof__(ve_init))dlsym(ve_dl, "ve_ttsInitialize");
        ve_uninit   = (__typeof__(ve_uninit))dlsym(ve_dl, "ve_ttsUnInitialize");
        ve_open     = (__typeof__(ve_open))dlsym(ve_dl, "ve_ttsOpen");
        ve_close    = (__typeof__(ve_close))dlsym(ve_dl, "ve_ttsClose");
        ve_setp     = (__typeof__(ve_setp))dlsym(ve_dl, "ve_ttsSetParamList");
        ve_setdev   = (__typeof__(ve_setdev))dlsym(ve_dl, "ve_ttsSetOutDevice");
        ve_speak    = (__typeof__(ve_speak))dlsym(ve_dl, "ve_ttsProcessText2Speech");
        ve_load_res = (__typeof__(ve_load_res))dlsym(ve_dl, "ve_ttsResourceLoad");
        ve_stop     = (__typeof__(ve_stop))dlsym(ve_dl, "ve_ttsStop");
        if (!ve_init || !ve_open || !ve_setp || !ve_setdev || !ve_speak) {
            err = "libve151.so missing ve_tts* symbols";
            return false;
        }

        dc.dirs[0] = voice_dir;
        dc.ndirs = 1;
        if (common_dir && *common_dir) dc.dirs[dc.ndirs++] = common_dir;
        dc.skip_user_rules = !use_rules;

        ve_install ins{};
        ins.format_version = 0x0520;
        ins.broker_info = patched_broker.c_str();
        ins.heap_if = &g_ve_heap;
        ins.critsec_if = &g_ve_cs;
        ins.stream_if = &g_ve_stream;
        ins.mapping_if = &g_ve_map;
        ins.data_class = &dc;

        ve_err e = ve_init(&ins, &ve_speech);
        if (e != VE_OK) {
            char tmp[64]; snprintf(tmp, sizeof tmp, "ve_ttsInitialize failed: 0x%x", e);
            err = tmp; return false;
        }
        e = ve_open(ve_speech, nullptr, nullptr, &ve_inst, nullptr);
        if (e != VE_OK) {
            char tmp[64]; snprintf(tmp, sizeof tmp, "ve_ttsOpen failed: 0x%x", e);
            err = tmp; return false;
        }

        ve_param params[5];
        memset(params, 0, sizeof params);
        params[0].id = VE_PARAM_LANGUAGE; snprintf(params[0].u.string, sizeof params[0].u.string, "%s", lang.c_str());
        params[1].id = VE_PARAM_VOICE; snprintf(params[1].u.string, sizeof params[1].u.string, "%s", voice.c_str());
        params[2].id = VE_PARAM_VOICE_MODEL; snprintf(params[2].u.string, sizeof params[2].u.string, "%s", model.c_str());
        params[3].id = VE_PARAM_FREQUENCY; params[3].u.value = 22;
        params[4].id = VE_PARAM_TYPE_OF_CHAR; params[4].u.value = 1; /* UTF-16 */
        e = ve_setp(ve_inst, params, 5);
        if (e != VE_OK) {
            char tmp[64]; snprintf(tmp, sizeof tmp, "ve_ttsSetParamList failed: 0x%x", e);
            err = tmp; return false;
        }

        /* Optionally load iOS 16 Apple pronunciation + emoji rules when enabled */
        if (use_rules && ve_load_res && common_dir && *common_dir) {
            static const struct { const char *code; const char *ietf; } kMap[] = {
                {"ARW","ar-001"}, {"CAH","zh-HK"}, {"CZC","cs-CZ"}, {"DAD","da-DK"},
                {"DUB","nl-BE"}, {"DUN","nl-NL"}, {"ENA","en-AU"}, {"ENE","en-IE"},
                {"ENG","en-GB"}, {"ENI","en-IN"}, {"ENU","en-US"}, {"ENZ","en-ZA"},
                {"FIF","fi-FI"}, {"FRC","fr-CA"}, {"FRF","fr-FR"}, {"GED","de-DE"},
                {"GRG","el-GR"}, {"HEI","he-IL"}, {"HII","hi-IN"}, {"HUH","hu-HU"},
                {"IDI","id-ID"}, {"ITI","it-IT"}, {"JPJ","ja-JP"}, {"KOK","ko-KR"},
                {"MNC","zh-CN"}, {"MNT","zh-TW"}, {"NON","nb-NO"}, {"PLP","pl-PL"},
                {"PTB","pt-BR"}, {"PTP","pt-PT"}, {"ROR","ro-RO"}, {"RUR","ru-RU"},
                {"SKS","sk-SK"}, {"SPE","es-ES"}, {"SPM","es-MX"}, {"SWS","sv-SE"},
                {"THT","th-TH"}, {"TRT","tr-TR"},
            };
            std::string langcode = extract_xml_tag(broker, "langcode");
            std::string ietf = extract_xml_tag(broker, "langietf");
            for (char &c : ietf) if (c == '_') c = '-';
            if (ietf.empty() && !langcode.empty()) {
                for (const auto &m : kMap) {
                    if (strcasecmp(langcode.c_str(), m.code) == 0) { ietf = m.ietf; break; }
                }
            }
            if (!ietf.empty()) {
                const char *fmts[3] = {
                    "%s/../rules/%s",
                    "%s/../../ve2/rules/%s",
                    "%s/../../../ios16/TTSResources/rules/%s",
                };
                std::string rdir;
                for (const char *fmt : fmts) {
                    char buf[1024];
                    snprintf(buf, sizeof buf, fmt, common_dir, ietf.c_str());
                    struct stat st;
                    if (stat(buf, &st) == 0 && S_ISDIR(st.st_mode)) { rdir = buf; break; }
                }
                if (!rdir.empty()) {
                    auto load_one = [&](const std::string &p, const char *mime) {
                        std::vector<uint8_t> d;
                        if (!read_file_bytes(p, d) || d.empty()) return;
                        ve_handle rh{nullptr, 0};
                        ve_load_res(ve_inst, mime, (uint32_t)d.size(), d.data(), &rh);
                    };
                    load_one(rdir + "/userdct.dat", "application/edct-bin-dictionary");
                    load_one(rdir + "/override.rules", "application/x-vocalizer-rettt+text");
                    load_one(rdir + "/user.rules", "application/x-vocalizer-rettt+text");
                }
            }
        }
        ve_ready = true;
        return true;
    }
};

} // namespace

/* ============================================================================
 * Exported C Bridge API (bridge.h)
 * ========================================================================== */

struct atzb {
    NeuralSiriEngine eng;
};

extern "C" {

atzb *atzb_open(const char *voice_dir, const char *common_dir, int use_rules,
                atz_voice_info *info, atz_log_cb log_cb, char *err, size_t errlen) {
    detect_cpu_features();
    auto set_err = [&](const std::string &s) {
        if (err && errlen) snprintf(err, errlen, "%s", s.c_str());
    };
    if (!voice_dir || !*voice_dir) { set_err("empty voice_dir"); return nullptr; }

    auto holder = std::make_unique<atzb>();
    auto &e = holder->eng;
    e.log = log_cb ? log_cb : default_log;
    e.x16_buf.resize(4096);

    /* Single thread is 2.05x real-time on Pixel 10 with 200ms TTFA and zero thread overhead */
    int n_thr = 1;
    if (const char *ev = getenv("NEURALSIRI_THREADS")) {
        int v = atoi(ev);
        if (v >= 1 && v <= 4) n_thr = v;
    }
    e.pool.init(n_thr);

    /* 1. Parse gryphon.cfg */
    std::string cfg_str;
    JVal cfg;
    if (!read_file_str(std::string(voice_dir) + "/gryphon.cfg", cfg_str) || !parse_json(cfg_str, cfg)) {
        set_err("cannot parse gryphon.cfg");
        return nullptr;
    }
    const JVal *pipe = cfg.get("pipeline");
    if (!pipe || pipe->type != JVal::J_ARR) { set_err("gryphon.cfg missing pipeline"); return nullptr; }
    std::string wrnn_file = "wavernn_h448_s0.0_fp32.sub2.gumbel.16.espresso.weights";
    for (const auto &stage : pipe->arr) {
        std::string sid = stage.str_or("id");
        const JVal *p = stage.get("params");
        if (!p) continue;
        if (sid == "prompt_partition") {
            e.pause_thresh = (int)p->int_or("pause_threshold_base", 200);
        } else if (sid == "neural_adapter") {
            e.word_bnd = p->str_or("word_boundary_marker", "#");
            e.end_period = p->str_or("end_period", ".");
            e.eos = p->str_or("eos", "~");
            const JVal *pm = p->get("phone_map");
            if (pm && pm->type == JVal::J_OBJ) {
                for (const auto &kv : pm->obj) {
                    if (kv.second.type == JVal::J_NUM) e.phone_map[kv.first] = (int)llround(kv.second.num);
                }
            }
        } else if (sid == "espresso_wavernn") {
            std::string amx = p->str_or("amx_model_path");
            if (amx.size() > 4 && amx.substr(amx.size() - 4) == ".net") {
                wrnn_file = amx.substr(0, amx.size() - 4) + ".weights";
            }
        }
    }
    if (e.phone_map.empty()) { set_err("empty phone_map in gryphon.cfg"); return nullptr; }

    /* 2. Load Tacotron16 & WaveRNN weights */
    std::string lerr;
    std::string taco_dir = std::string(voice_dir) + "/tacotron16";
    if (!file_exists(taco_dir + "/code.nitroir")) taco_dir = std::string(voice_dir) + "/tacotron";
    if (!e.taco.load(taco_dir, lerr)) { set_err(lerr); return nullptr; }
    if (!e.wrnn.load(std::string(voice_dir) + "/" + wrnn_file, lerr)) { set_err(lerr); return nullptr; }

    /* 3. Initialize Vocalizer 5.2.4 frontend (libve151.so) */
    if (!e.init_frontend(voice_dir, common_dir, use_rules, info, lerr)) {
        set_err(lerr);
        return nullptr;
    }

    logf(e.log, "neural_siri opened %s (%s, vocab=%d, fp16_neon=%d, threads=%d)",
         info ? info->voice : "?", info ? info->language : "?",
         e.taco.vocab_size, (int)g_has_fp16_neon, e.pool.n_threads);
    return holder.release();
}

int atzb_set_prosody(atzb *b, int rate, int pitch) {
    if (!b) return -1;
    if (rate < 50) rate = 50;
    if (rate > 400) rate = 400;
    if (pitch < 50) pitch = 50;
    if (pitch > 200) pitch = 200;
    b->eng.rate.store(rate, std::memory_order_relaxed);
    b->eng.pitch.store(pitch, std::memory_order_relaxed);
    return 0;
}

uint32_t atzb_speak(atzb *b, const uint16_t *text, size_t len,
                    atz_pcm_cb on_pcm, atz_word_cb on_word, void *user) {
    if (!b || !text || len == 0) return 0;
    auto &e = b->eng;
    e.stop_flag.store(false, std::memory_order_release);

    /* 1. Run Vocalizer frontend -> sentences of L&H+ phoneme IDs */
    FeCollector col;
    col.phone_map = &e.phone_map;
    col.word_bnd = e.word_bnd;
    col.end_period = e.end_period;
    col.eos = e.eos;
    col.pause_thresh = e.pause_thresh;
    col.src_u16 = text;
    col.src_len = len;

    ve_outdevice dev{ &col, ve_on_notify };
    ve_err err = e.ve_setdev(e.ve_inst, &dev);
    if (err != VE_OK) return err;

    ve_intext it{ 0, (uint32_t)(len * 2), text };
    err = e.ve_speak(e.ve_inst, &it);
    if (err != VE_OK && err != VE_E_STOPPED) return err;
    if (e.stop_flag.load(std::memory_order_acquire)) return 0;

    /* 2. Synthesize each sentence through Tacotron 2 -> mel rate resample -> WaveRNN */
    uint32_t total_samples = 0;
    std::vector<float> mel_raw, mel_rs;

    for (size_t si = 0; si < col.sentences.size(); si++) {
        if (e.stop_flag.load(std::memory_order_acquire)) break;
        const auto &sent = col.sentences[si];
        int L = e.run_tacotron(sent.phone_ids, mel_raw);
        if (L <= 0 || e.stop_flag.load(std::memory_order_acquire)) break;

        int L2 = NeuralSiriEngine::resample_mel(mel_raw, L, e.rate.load(std::memory_order_relaxed), mel_rs);

        /* Emit approximate word callbacks before audio plays */
        if (on_word && !sent.words.empty()) {
            uint32_t sent_samples = (uint32_t)L2 * 240;
            size_t nw = sent.words.size();
            for (size_t wi = 0; wi < nw; wi++) {
                uint32_t pos = total_samples + (uint32_t)((uint64_t)sent_samples * wi / nw);
                on_word(user, sent.words[wi].first, sent.words[wi].second, pos);
            }
        }

        if (!e.run_wavernn_streaming(mel_rs, L2, on_pcm, user, total_samples)) break;

        /* Short 120 ms natural pause between sentences */
        if (si + 1 < col.sentences.size() && !e.stop_flag.load(std::memory_order_acquire)) {
            int16_t sil[480] = {0};
            for (int k = 0; k < 6; k++) {
                if (e.stop_flag.load(std::memory_order_acquire)) break;
                total_samples += 480;
                if (on_pcm && on_pcm(user, sil, 480) != 0) return 0;
            }
        }
    }
    return 0;
}

void atzb_stop(atzb *b) {
    if (!b) return;
    b->eng.stop_flag.store(true, std::memory_order_release);
}

void atzb_close(atzb *b) {
    delete b;
}

} // extern "C"
