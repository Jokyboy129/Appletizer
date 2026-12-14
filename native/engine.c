#define _GNU_SOURCE
#include "engine.h"
#include "bridge.h"
#include "ve.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Samples per engine output buffer. Smaller means the first audio arrives
 * sooner, which is what a screen reader notices. */
#define PCM_SAMPLES 1024
#define MAX_MARKS 32
#define MT_MAX_QUEUED_FRAMES (22050 * 4)

typedef struct mt_event {
    struct mt_event *next;
    int is_word;
    uint32_t w_start, w_end, w_sample;
    size_t nframes;
    int16_t pcm[];
} mt_event;

static void log_stderr(const char *msg) { fprintf(stderr, "appletizer: %s\n", msg); }
static atz_log_cb log_fn = log_stderr;

void atz_set_log(atz_log_cb log) { log_fn = log ? log : log_stderr; }

static void logf_(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_fn(buf);
}

/* ---- data class: where resource names resolve to files -------------------- */

typedef struct {
    const char *dirs[2];
    int ndirs;
    int skip_user_rules;
} data_class;

/*
 * The engine asks for resources by broker name ("clc/plp/cfg3", "lid") or by
 * file name ("broker.hdr"). Apple's rule, kept exactly: slashes become
 * underscores, a name with no dot gets ".dat", and the first search directory
 * holding the result wins.
 */
static int resolve(const data_class *dc, const char *name, char *out, size_t outlen) {
    char file[512];
    size_t n = 0;
    int dot = 0;
    for (const char *p = name; *p && n < sizeof file - 5; p++) {
        if (*p == '.') dot = 1;
        file[n++] = *p == '/' ? '_' : *p;
    }
    file[n] = 0;
    if (!dot) strcat(file, ".dat");
    if (dc->skip_user_rules && strstr(file, "user_rules")) return 0;
    for (int i = 0; i < dc->ndirs; i++) {
        struct stat st;
        snprintf(out, outlen, "%s/%s", dc->dirs[i], file);
        if (stat(out, &st) == 0) return 1;
    }
    logf_("no file for resource %s (%s)", name, file);
    return 0;
}

/* ---- platform interfaces ---------------------------------------------------- */

static void *heap_alloc(void *h, uint32_t size) { (void)h; return malloc(size); }
static void *heap_calloc(void *h, uint32_t n, uint32_t size) { (void)h; return calloc(n, size); }
static void *heap_realloc(void *h, void *p, uint32_t size) { (void)h; return realloc(p, size); }
static void heap_free(void *h, void *p) { (void)h; free(p); }

static const ve_heap_if heap_if = { heap_alloc, heap_calloc, heap_realloc, heap_free };

static ve_err cs_open(void *cls, void *heap, void **out) {
    (void)cls; (void)heap;
    if (!out) return VE_E_ARG;
    pthread_mutex_t *m = malloc(sizeof *m);
    if (!m) return VE_E_NOMEM;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    int r = pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    if (r) { free(m); return VE_E_SYSTEM; }
    *out = m;
    return VE_OK;
}
static ve_err cs_close(void *cs) {
    if (!cs) return VE_OK;
    if (pthread_mutex_destroy(cs)) return VE_E_SYSTEM;
    free(cs);
    return VE_OK;
}
static ve_err cs_enter(void *cs) { return cs && pthread_mutex_lock(cs) ? VE_E_SYSTEM : VE_OK; }
static ve_err cs_leave(void *cs) { return cs && pthread_mutex_unlock(cs) ? VE_E_SYSTEM : VE_OK; }

static const ve_critsec_if critsec_if = { cs_open, cs_close, cs_enter, cs_leave };

static ve_err st_open(void *dcp, void *heap, const char *name, const char *mode, void **out) {
    (void)heap;
    char path[1024];
    if (!name || !mode || !out) return VE_E_ARG;
    if (!resolve(dcp, name, path, sizeof path)) return VE_E_NOTFOUND;
    FILE *f = fopen(path, mode);
    if (!f) return VE_E_OPEN;
    *out = f;
    return VE_OK;
}
static ve_err st_close(void *s) {
    if (!s) return VE_E_ARG;
    return fclose(s) ? VE_E_CLOSE : VE_OK;
}
static uint32_t st_read(void *buf, uint32_t size, uint32_t count, void *s) {
    return s ? (uint32_t)fread(buf, size, count, s) : 0;
}
static ve_err st_seek(void *s, uint32_t offset, uint32_t origin, uint32_t backwards) {
    if (!s) return VE_E_ARG;
    long off = backwards == (uint32_t)-1 ? -(long)offset : (long)offset;
    int whence = origin == VE_SEEK_CUR ? SEEK_CUR : origin == VE_SEEK_END ? SEEK_END : SEEK_SET;
    return fseek(s, off, whence) ? VE_E_SEEK : VE_OK;
}
static uint32_t st_size(void *s) {
    struct stat st;
    if (!s || fstat(fileno(s), &st)) return 0;
    return (uint32_t)st.st_size;
}
static ve_err st_error(void *s) {
    if (!s) return VE_E_ARG;
    return ferror(s) ? VE_E_STREAM : VE_OK;
}
static uint32_t st_write(const void *buf, uint32_t size, uint32_t count, void *s) {
    return s ? (uint32_t)fwrite(buf, size, count, s) : 0;
}

static const ve_stream_if stream_if = {
    st_open, st_close, st_read, st_seek, st_size, st_error, st_write,
};

typedef struct {
    const uint8_t *base;
    size_t size;
} mapping;

/* Whole-file read-only mappings: the voice files are what the engine reads
 * most, and the page cache shares them between engines for free. */
static ve_err mp_open(void *dcp, void *heap, const char *name, void **out) {
    (void)heap;
    char path[1024];
    if (!name || !out) return VE_E_ARG;
    if (!resolve(dcp, name, path, sizeof path)) return VE_E_NOTFOUND;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return VE_E_OPEN;
    struct stat st;
    if (fstat(fd, &st)) { close(fd); return VE_E_OPEN; }
    mapping *m = calloc(1, sizeof *m);
    if (!m) { close(fd); return VE_E_NOMEM; }
    m->size = (size_t)st.st_size;
    if (m->size) {
        void *p = mmap(NULL, m->size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            logf_("mmap %s: %s", path, strerror(errno));
            close(fd);
            free(m);
            return VE_E_SYSTEM;
        }
        m->base = p;
    }
    close(fd);
    *out = m;
    return VE_OK;
}
static ve_err mp_close(void *mp) {
    mapping *m = mp;
    if (!m) return VE_E_ARG;
    if (m->base) munmap((void *)m->base, m->size);
    free(m);
    return VE_OK;
}
static ve_err mp_map(void *mp, uint32_t offset, uint32_t *bytes, const void **data) {
    mapping *m = mp;
    if (!m || !data) return VE_E_ARG;
    if (offset > m->size) {
        *data = NULL;
        return VE_OK;
    }
    size_t avail = m->size - offset;
    *data = m->base + offset;
    if (bytes) *bytes = (*bytes == 0 || *bytes > avail) ? (uint32_t)avail : *bytes;
    return VE_OK;
}
static ve_err mp_unmap(void *mp, const void *data) { (void)data; return mp ? VE_OK : VE_E_ARG; }
static ve_err mp_freeze(void *mp) { (void)mp; return VE_OK; }

static const ve_mapping_if mapping_if = { mp_open, mp_close, mp_map, mp_unmap, mp_freeze };

/* ---- VE 2 (iOS 16+ Maui) 64-bit platform interfaces ------------------------- */

static void *ve2_heap_alloc(void *h, size_t size) { (void)h; return malloc(size); }
static void *ve2_heap_calloc(void *h, size_t n, size_t size) { (void)h; return calloc(n, size); }
static void *ve2_heap_realloc(void *h, void *p, size_t size) { (void)h; return realloc(p, size); }
static const ve2_heap_if ve2_heap = { ve2_heap_alloc, ve2_heap_calloc, ve2_heap_realloc, heap_free };

static ve_err ve2_cs_open(void *cls, void *heap, void **out) {
    (void)cls; (void)heap;
    if (!out) return VE2_E_ARG;
    pthread_mutex_t *m = malloc(sizeof *m);
    if (!m) return VE2_E_NOMEM;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    int r = pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    if (r) { free(m); return VE2_E_SYSTEM; }
    *out = m;
    return VE_OK;
}
static ve_err ve2_cs_close(void *cs) {
    if (!cs) return VE_OK;
    if (pthread_mutex_destroy(cs)) return VE2_E_SYSTEM;
    free(cs);
    return VE_OK;
}
static ve_err ve2_cs_enter(void *cs) { return cs && pthread_mutex_lock(cs) ? VE2_E_SYSTEM : VE_OK; }
static ve_err ve2_cs_leave(void *cs) { return cs && pthread_mutex_unlock(cs) ? VE2_E_SYSTEM : VE_OK; }
static const ve_critsec_if ve2_critsec = { ve2_cs_open, ve2_cs_close, ve2_cs_enter, ve2_cs_leave };

static ve_err ve2_st_open(void *dcp, void *heap, const char *name, const char *mode, void **out) {
    (void)heap;
    char path[1024];
    if (!name || !mode || !out) return VE2_E_ARG;
    if (!resolve(dcp, name, path, sizeof path)) return VE2_E_NOTFOUND;
    FILE *f = fopen(path, mode);
    if (!f) return VE2_E_OPEN;
    *out = f;
    return VE_OK;
}
static ve_err ve2_st_close(void *s) {
    if (!s) return VE2_E_ARG;
    return fclose(s) ? VE2_E_CLOSE : VE_OK;
}
static size_t ve2_st_read(void *buf, size_t size, size_t count, void *s) {
    return s ? fread(buf, size, count, s) : 0;
}
static ve_err ve2_st_seek(void *s, size_t offset, uint32_t origin, uint32_t backwards) {
    if (!s) return VE2_E_ARG;
    off_t off = backwards == (uint32_t)-1 ? -(off_t)offset : (off_t)offset;
    int whence = origin == VE_SEEK_CUR ? SEEK_CUR : origin == VE_SEEK_END ? SEEK_END : SEEK_SET;
    return fseeko(s, off, whence) ? VE2_E_SEEK : VE_OK;
}
static size_t ve2_st_size(void *s) {
    struct stat st;
    if (!s || fstat(fileno(s), &st)) return 0;
    return (size_t)st.st_size;
}
static ve_err ve2_st_error(void *s) {
    if (!s) return VE2_E_ARG;
    return ferror(s) ? VE2_E_STREAM : VE_OK;
}
static size_t ve2_st_write(const void *buf, size_t size, size_t count, void *s) {
    return s ? fwrite(buf, size, count, s) : 0;
}
static const ve2_stream_if ve2_stream = {
    ve2_st_open, ve2_st_close, ve2_st_read, ve2_st_seek, ve2_st_size, ve2_st_error, ve2_st_write,
};

static ve_err ve2_mp_open(void *dcp, void *heap, const char *name, void **out) {
    (void)heap;
    char path[1024];
    if (!name || !out) return VE2_E_ARG;
    if (!resolve(dcp, name, path, sizeof path)) return VE2_E_NOTFOUND;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return VE2_E_OPEN;
    struct stat st;
    if (fstat(fd, &st)) { close(fd); return VE2_E_OPEN; }
    mapping *m = calloc(1, sizeof *m);
    if (!m) { close(fd); return VE2_E_NOMEM; }
    m->size = (size_t)st.st_size;
    if (m->size) {
        void *p = mmap(NULL, m->size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            logf_("mmap %s: %s", path, strerror(errno));
            close(fd);
            free(m);
            return VE2_E_SYSTEM;
        }
        m->base = p;
    }
    close(fd);
    *out = m;
    return VE_OK;
}
static ve_err ve2_mp_close(void *mp) {
    mapping *m = mp;
    if (!m) return VE2_E_ARG;
    if (m->base) munmap((void *)m->base, m->size);
    free(m);
    return VE_OK;
}
static ve_err ve2_mp_map(void *mp, size_t offset, size_t *bytes, const void **data) {
    mapping *m = mp;
    if (!m || !data) return VE2_E_ARG;
    if (offset > m->size) {
        *data = NULL;
        return VE_OK;
    }
    size_t avail = m->size - offset;
    *data = m->base + offset;
    if (bytes) *bytes = (*bytes == 0 || *bytes > avail) ? avail : *bytes;
    return VE_OK;
}
static ve_err ve2_mp_unmap(void *mp, const void *data) { (void)data; return mp ? VE_OK : VE2_E_ARG; }
static const ve2_mapping_if ve2_mapping = {
    ve2_mp_open, ve2_mp_close, ve2_mp_map, ve2_mp_unmap, mp_freeze,
};

typedef struct {
    pthread_t tid;
    int started;
} ve2_thread;

static ve_err ve2_th_open(void *cls, void *heap, void **out) {
    (void)cls; (void)heap;
    if (!out) return VE2_E_ARG;
    ve2_thread *t = calloc(1, sizeof *t);
    if (!t) return VE2_E_NOMEM;
    *out = t;
    return VE_OK;
}
static ve_err ve2_th_close(void *th) {
    free(th);
    return VE_OK;
}
static ve_err ve2_th_start(void *th, void *(*fn)(void *), void *arg, size_t stack_size) {
    ve2_thread *t = th;
    if (!t || !fn) return VE2_E_ARG;
    pthread_attr_t attr, *ap = NULL;
    if (stack_size > 1024 * 1024) {
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, stack_size);
        ap = &attr;
    }
    int r = pthread_create(&t->tid, ap, fn, arg);
    if (ap) pthread_attr_destroy(&attr);
    if (r) return VE2_E_SYSTEM;
    t->started = 1;
    return VE_OK;
}
static ve_err ve2_th_join(void *th, void **retval) {
    ve2_thread *t = th;
    if (!t) return VE2_E_ARG;
    if (t->started) {
        void *ret = NULL;
        int r = pthread_join(t->tid, &ret);
        t->started = 0;
        if (retval) *retval = ret;
        if (r) return VE2_E_SYSTEM;
    }
    return VE_OK;
}
static ve_err ve2_th_sleep(void *th, uint32_t ms) {
    (void)th;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
    return VE_OK;
}
static ve_err ve2_th_id(void *th, uint32_t *out_id) {
    (void)th;
    if (out_id) *out_id = (uint32_t)(uintptr_t)pthread_self();
    return VE_OK;
}
static const ve2_thread_if ve2_thread_ops = {
    ve2_th_open, ve2_th_close, ve2_th_start, ve2_th_join, ve2_th_sleep, ve2_th_id,
};

static ve_err ve2_sm_open(void *cls, void *heap, int32_t initial, int32_t max_count, void **out) {
    (void)cls; (void)heap; (void)max_count;
    if (!out || initial < 0) return VE2_E_ARG;
    sem_t *s = malloc(sizeof *s);
    if (!s) return VE2_E_NOMEM;
    if (sem_init(s, 0, (unsigned)initial)) { free(s); return VE2_E_SYSTEM; }
    *out = s;
    return VE_OK;
}
static ve_err ve2_sm_close(void *sm) {
    if (!sm) return VE_OK;
    sem_destroy(sm);
    free(sm);
    return VE_OK;
}
static ve_err ve2_sm_acq(void *sm) {
    if (!sm) return VE2_E_ARG;
    while (sem_wait(sm) == -1)
        if (errno != EINTR) return VE2_E_SYSTEM;
    return VE_OK;
}
static ve_err ve2_sm_rel(void *sm) {
    if (!sm) return VE2_E_ARG;
    return sem_post(sm) ? VE2_E_SYSTEM : VE_OK;
}
static const ve2_sem_if ve2_sem_ops = { ve2_sm_open, ve2_sm_close, ve2_sm_acq, ve2_sm_rel };

/* ---- engine libraries --------------------------------------------------------- */

/* Each converted engine is its own library with the same ve_* names, so they
 * are opened locally and called through a table rather than linked. */
typedef struct {
    char *path;
    int is_ve2;
    int is_eci;
    __typeof__(ve_ttsInitialize) *initialize;
    __typeof__(ve_ttsUnInitialize) *uninitialize;
    __typeof__(ve_ttsOpen) *open;
    __typeof__(ve_ttsClose) *close;
    __typeof__(ve_ttsSetParamList) *set_params;
    __typeof__(ve_ttsSetOutDevice) *set_out_device;
    __typeof__(ve_ttsProcessText2Speech) *speak;
    __typeof__(ve_ttsStop) *stop;
    __typeof__(ve_ttsResourceLoad) *load_resource;
    /* VE 2 variants with 64-bit size_t / 4-arg ve_ttsOpen. */
    ve2_initialize_fn ve2_initialize;
    ve2_open_fn ve2_open;
    ve2_speak_fn ve2_speak;
    ve2_load_resource_fn ve2_load_resource;
    /* ETI Eloquence (Kona) ECI C API. */
    void (*eci_set_ini)(const char *, int);
    int (*eci_get_langs)(int *, int *);
    void *(*eci_new_ex)(int);
    void (*eci_delete)(void *);
    int (*eci_reset)(void *);
    int (*eci_set_param)(void *, int, int);
    int (*eci_copy_voice)(void *, int, int);
    int (*eci_set_voice_param)(void *, int, int, int);
    void (*eci_register_cb)(void *, int (*)(void *, int, long, void *), void *);
    int (*eci_set_out_buf)(void *, int, int16_t *);
    int (*eci_add_text)(void *, const char *);
    int (*eci_synthesize)(void *);
    int (*eci_synchronize)(void *);
    int (*eci_stop)(void *);
    int (*eci_clear_input)(void *);
    void *(*eci_new_dict)(void *);
    int (*eci_load_dict)(void *, void *, int, const char *);
    int (*eci_update_dict)(void *, void *, int, const char *, const char *);
    int (*eci_set_dict)(void *, void *);
    void (*eci_delete_dict)(void *, void *);
    /* Apple MacinTalk (MacinTalk 3 / Pro / MEOW) C API + shim helpers. */
    int is_macintalk;
    int32_t (*mt_open)(void **chan);
    int32_t (*mt_close)(void *chan);
    int32_t (*mt_use_voice)(void *chan, const void *spec, void *bundle);
    int32_t (*mt_speak)(void *chan, const void *cfstr, const void *opts);
    int32_t (*mt_stop)(void *chan, uintptr_t where);
    int32_t (*mt_set_prop)(void *chan, const void *prop, const void *val);
    int32_t (*mt_copy_prop)(void *chan, const void *prop, const void **out);
    void (*mt_set_dict_dir)(const char *dir);
    void *(*mt_create_bundle)(const char *dir, const char *ident);
    void *(*mt_create_str_u16)(const uint16_t *chars, size_t len);
    void *(*mt_create_str_u8)(const char *s);
    void *(*mt_create_num_i64)(int64_t v);
    void *(*mt_create_num_f32)(float v);
    int (*mt_get_num_f32)(const void *num, float *out);
    void (*mt_release)(const void *obj);
    void *(*mt_create_sink)(void (*on_pcm)(void *, const int16_t *, size_t), void *user, int *out_sr);
    void (*mt_destroy_sink)(void *sink);
    /* Set instead of the above for an engine run inside an emulator. */
    __typeof__(atzb_open) *bridge_open;
    __typeof__(atzb_set_prosody) *bridge_prosody;
    __typeof__(atzb_speak) *bridge_speak;
    __typeof__(atzb_stop) *bridge_stop;
    __typeof__(atzb_close) *bridge_close;
} ve_api;

static void eci_init_ini(const ve_api *a, const char *lib_path) {
    if (!a->eci_set_ini) return;
    char dir[1024];
    Dl_info dli;
    const char *src = (dladdr((void *)a->eci_new_ex, &dli) && dli.dli_fname) ? dli.dli_fname : lib_path;
    const char *slash = strrchr(src, '/');
    if (slash && (size_t)(slash - src) < sizeof dir) {
        size_t n = (size_t)(slash - src);
        memcpy(dir, src, n);
        dir[n] = 0;
    } else {
        snprintf(dir, sizeof dir, ".");
    }
    static const struct { int id; const char *dot; const char *lib; } klangs[] = {
        { 0x00010000, "1.0", "enu" },
        { 0x00010001, "1.1", "eng" },
        { 0x00020000, "2.0", "esp" },
        { 0x00020001, "2.1", "esm" },
        { 0x00030000, "3.0", "fra" },
        { 0x00030001, "3.1", "frc" },
        { 0x00040000, "4.0", "deu" },
        { 0x00050000, "5.0", "ita" },
        { 0x00070001, "7.1", "ptb" },
        { 0x00090000, "9.0", "fin" },
    };
    const int nklangs = (int)(sizeof klangs / sizeof klangs[0]);
    /* Try standard ECI section key formats until eciGetAvailableLanguages reports languages. */
    for (int mode = 0; mode < 6; mode++) {
        char *ini = malloc(8192);
        if (!ini) return;
        size_t pos = 0;
        for (int i = 0; i < nklangs; i++) {
            char hdr[32];
            int lang = (klangs[i].id >> 16) & 0xFFFF;
            int dial = klangs[i].id & 0xFFFF;
            if (mode == 0) snprintf(hdr, sizeof hdr, "%s", klangs[i].dot);
            else if (mode == 1) snprintf(hdr, sizeof hdr, "%02d.%02d", lang, dial);
            else if (mode == 2) snprintf(hdr, sizeof hdr, "%d", klangs[i].id);
            else if (mode == 3) snprintf(hdr, sizeof hdr, "0x%08x", klangs[i].id);
            else if (mode == 4) snprintf(hdr, sizeof hdr, "%08x", klangs[i].id);
            else snprintf(hdr, sizeof hdr, "%s", klangs[i].lib);
            pos += (size_t)snprintf(ini + pos, 8192 - pos,
                                    "[%s]\nPath=%s/libeci_%s.so\nVersion=6.1\n\n",
                                    hdr, dir, klangs[i].lib);
        }
        a->eci_set_ini(ini, (int)pos);
        int langs[32], n = 32;
        if (a->eci_get_langs) a->eci_get_langs(langs, &n);
        if (n > 0) {
            logf_("eci: configured %d languages (mode %d, dir %s)", n, mode, dir);
            return; /* Keep ini allocated for the lifetime of the process. */
        }
        free(ini);
    }
    logf_("eci: warning: eciGetAvailableLanguages returned 0 in all modes (dir %s)", dir);
}

#define MAX_LIBS 16
static ve_api libs[MAX_LIBS];
static int nlibs;
static pthread_mutex_t libs_lock = PTHREAD_MUTEX_INITIALIZER;

/* Libraries stay loaded for the life of the process. */
static const ve_api *load_api(const char *path, char *err, size_t errlen) {
    const ve_api *found = NULL;
    pthread_mutex_lock(&libs_lock);
    for (int i = 0; i < nlibs && !found; i++)
        if (!strcmp(libs[i].path, path)) found = &libs[i];
    if (found) goto out;
    if (nlibs == MAX_LIBS) {
        snprintf(err, errlen, "too many engine libraries");
        goto out;
    }
    void *dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        snprintf(err, errlen, "dlopen %s: %s", path, dlerror());
        goto out;
    }
    ve_api a = { .path = strdup(path) };
#define SYM(field, name) \
    if (!(*(void **)&a.field = dlsym(dl, name))) { \
        snprintf(err, errlen, "%s lacks %s", path, name); \
        free(a.path); \
        goto out; \
    }
    if ((*(void **)&a.bridge_open = dlsym(dl, "atzb_open"))) {
        SYM(bridge_prosody, "atzb_set_prosody")
        SYM(bridge_speak, "atzb_speak")
        SYM(bridge_stop, "atzb_stop")
        SYM(bridge_close, "atzb_close")
        goto loaded;
    }
    if ((*(void **)&a.mt_open = dlsym(dl, "SEOpenSpeechChannel"))) {
        a.is_macintalk = 1;
        SYM(mt_close, "SECloseSpeechChannel")
        SYM(mt_use_voice, "SEUseVoice")
        SYM(mt_speak, "SESpeakCFString")
        SYM(mt_stop, "SEStopSpeechAt")
        SYM(mt_set_prop, "SESetSpeechProperty")
        SYM(mt_copy_prop, "SECopySpeechProperty")
        SYM(mt_set_dict_dir, "atz_mt_set_dict_dir")
        SYM(mt_create_bundle, "atz_mt_create_bundle")
        SYM(mt_create_str_u16, "atz_mt_create_string_utf16")
        SYM(mt_create_str_u8, "atz_mt_create_string_utf8")
        SYM(mt_create_num_i64, "atz_mt_create_num_i64")
        SYM(mt_create_num_f32, "atz_mt_create_num_f32")
        SYM(mt_get_num_f32, "atz_mt_get_num_f32")
        SYM(mt_release, "atz_mt_release")
        SYM(mt_create_sink, "atz_mt_create_sink")
        SYM(mt_destroy_sink, "atz_mt_destroy_sink")
        goto loaded;
    }
    if ((*(void **)&a.eci_new_ex = dlsym(dl, "eciNewEx"))) {
        a.is_eci = 1;
        *(void **)&a.eci_set_ini = dlsym(dl, "eciSetIniContent");
        *(void **)&a.eci_get_langs = dlsym(dl, "eciGetAvailableLanguages");
        SYM(eci_delete, "eciDelete")
        SYM(eci_reset, "eciReset")
        SYM(eci_set_param, "eciSetParam")
        SYM(eci_copy_voice, "eciCopyVoice")
        SYM(eci_set_voice_param, "eciSetVoiceParam")
        SYM(eci_register_cb, "eciRegisterCallback")
        SYM(eci_set_out_buf, "eciSetOutputBuffer")
        SYM(eci_add_text, "eciAddText")
        SYM(eci_synthesize, "eciSynthesize")
        SYM(eci_synchronize, "eciSynchronize")
        SYM(eci_stop, "eciStop")
        SYM(eci_clear_input, "eciClearInput")
        *(void **)&a.eci_new_dict = dlsym(dl, "eciNewDict");
        *(void **)&a.eci_load_dict = dlsym(dl, "eciLoadDict");
        *(void **)&a.eci_update_dict = dlsym(dl, "eciUpdateDict");
        *(void **)&a.eci_set_dict = dlsym(dl, "eciSetDict");
        *(void **)&a.eci_delete_dict = dlsym(dl, "eciDeleteDict");
        eci_init_ini(&a, path);
        goto loaded;
    }
    a.is_ve2 = dlsym(dl, "ve_ttsGetErrorString") != NULL;
    if (a.is_ve2) {
        SYM(ve2_initialize, "ve_ttsInitialize")
        SYM(ve2_open, "ve_ttsOpen")
        SYM(ve2_speak, "ve_ttsProcessText2Speech")
        SYM(ve2_load_resource, "ve_ttsResourceLoad")
    } else {
        SYM(initialize, "ve_ttsInitialize")
        SYM(open, "ve_ttsOpen")
        SYM(speak, "ve_ttsProcessText2Speech")
        SYM(load_resource, "ve_ttsResourceLoad")
    }
    SYM(uninitialize, "ve_ttsUnInitialize")
    SYM(close, "ve_ttsClose")
    SYM(set_params, "ve_ttsSetParamList")
    SYM(set_out_device, "ve_ttsSetOutDevice")
    SYM(stop, "ve_ttsStop")
#undef SYM
loaded:
    libs[nlibs] = a;
    found = &libs[nlibs++];
out:
    pthread_mutex_unlock(&libs_lock);
    return found;
}

/* ---- engine ------------------------------------------------------------------ */

#define MAX_RES_BUFS 16

struct atz_engine {
    const ve_api *ve;
    atzb *bridge;
    void *eci;
    void *eci_dict;
    int eci_base_speed;
    int eci_base_pitch;
    int16_t eci_pcm[2048];
    /* MacinTalk channel state */
    void *mt_chan;
    void *mt_bundle;
    void *mt_sink;
    float mt_base_rate;
    float mt_base_pitch;
    int mt_last_rate;
    int mt_last_pitch;
    pthread_mutex_t mt_mu;
    pthread_cond_t mt_cv;
    mt_event *mt_head, *mt_tail;
    size_t mt_queued_frames;
    int mt_active;
    int mt_done;
    uint32_t mt_samples_emitted;
    data_class dc;
    char *voice_dir, *common_dir;
    char *broker;              /* broker.hdr text handed to the engine */
    void *res_bufs[MAX_RES_BUFS];
    int n_res_bufs;
    ve_handle speech, instance;
    atz_voice_info info;

    /* per-utterance state, touched by the notify callback */
    int16_t pcm[PCM_SAMPLES];
    ve_mark marks[MAX_MARKS];
    ve2_mark marks2[MAX_MARKS];
    atz_pcm_cb on_pcm;
    atz_word_cb on_word;
    void *user;
    volatile int stopping;
};

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) {
        buf[n] = 0;
        if (len) *len = (size_t)n;
    }
    return buf;
}

static void tag(const char *xml, const char *name, char *out, size_t outlen) {
    char open[64], close_[64];
    snprintf(open, sizeof open, "<%s>", name);
    snprintf(close_, sizeof close_, "</%s>", name);
    out[0] = 0;
    const char *a = strstr(xml, open);
    if (!a) return;
    a += strlen(open);
    const char *b = strstr(a, close_);
    if (!b) return;
    size_t n = (size_t)(b - a) < outlen - 1 ? (size_t)(b - a) : outlen - 1;
    memcpy(out, a, n);
    out[n] = 0;
}

static void set_string(ve_param *p, uint32_t id, const char *s) {
    memset(p, 0, sizeof *p);
    p->id = id;
    snprintf(p->u.string, sizeof p->u.string, "%s", s);
}

static void set_value(ve_param *p, uint32_t id, uint16_t v) {
    memset(p, 0, sizeof *p);
    p->id = id;
    p->u.value = v;
}

static ve_err notify(ve_handle inst, void *user, ve_callback_msg *msg) {
    (void)inst;
    atz_engine *e = user;
    ve_outdata *out = msg->param;
    switch (msg->message) {
    case VE_MSG_OUTBUFREQ:
        if (e->stopping) return VE_E_NOBUFFER;
        out->pcm = e->pcm;
        out->pcm_bytes = sizeof e->pcm;
        out->mark_list = e->marks;
        out->marks = sizeof e->marks;
        return VE_OK;
    case VE_MSG_OUTBUFDONE:
        if (e->on_word) {
            for (uint32_t i = 0; i < out->marks && i < MAX_MARKS; i++) {
                const ve_mark *m = &out->mark_list[i];
                if (m->type == VE_MRK_WORD)
                    e->on_word(e->user, m->src_pos / 2, (m->src_pos + m->src_len) / 2, m->dest_pos);
            }
        }
        /* Refusing the next buffer request is what ends synthesis here;
         * ve_ttsStop is for other threads. */
        if (out->pcm_bytes && e->on_pcm && !e->stopping &&
            e->on_pcm(e->user, out->pcm, out->pcm_bytes / 2))
            e->stopping = 1;
        return VE_OK;
    default:
        return VE_OK;
    }
}

static ve_err notify_ve2(ve_handle inst, void *user, ve_callback_msg *msg) {
    (void)inst;
    atz_engine *e = user;
    ve2_outdata *out = msg->param;
    switch (msg->message) {
    case VE_MSG_OUTBUFREQ:
        if (e->stopping) return VE2_E_NOBUFFER;
        out->pcm = e->pcm;
        out->pcm_bytes = sizeof e->pcm;
        out->mark_list = e->marks2;
        out->marks = sizeof e->marks2;
        return VE_OK;
    case VE_MSG_OUTBUFDONE:
        if (e->on_word) {
            for (size_t i = 0; i < out->marks && i < MAX_MARKS; i++) {
                const ve2_mark *m = &out->mark_list[i];
                if (m->type == VE_MRK_WORD)
                    e->on_word(e->user, (uint32_t)(m->src_pos / 2),
                               (uint32_t)((m->src_pos + m->src_len) / 2),
                               (uint32_t)m->dest_pos);
            }
        }
        if (out->pcm_bytes && e->on_pcm && !e->stopping &&
            e->on_pcm(e->user, out->pcm, out->pcm_bytes / 2))
            e->stopping = 1;
        return VE_OK;
    default:
        return VE_OK;
    }
}

static int eci_cb(void *h, int msg, long lparam, void *data) {
    (void)h;
    atz_engine *e = data;
    if (msg == 0 /* eciWaveformBuffer */) {
        if (e->stopping) return 2 /* eciDataAbort */;
        if (lparam > 0 && e->on_pcm) {
            if (e->on_pcm(e->user, e->eci_pcm, (size_t)lparam)) {
                e->stopping = 1;
                return 2;
            }
        }
    }
    return 1 /* eciDataProcessed */;
}

static int tag_int(const char *xml, const char *name, int def) {
    char buf[32];
    tag(xml, name, buf, sizeof buf);
    return buf[0] ? atoi(buf) : def;
}

static int load_resource_path(atz_engine *e, const char *path, const char *mime) {
    if (e->n_res_bufs >= MAX_RES_BUFS) return 0;
    size_t len = 0;
    char *data = read_file(path, &len);
    if (!data || !len) { free(data); return 0; }
    ve_handle h;
    ve_err r = e->ve->is_ve2
        ? e->ve->ve2_load_resource(e->instance, mime, len, data, &h)
        : e->ve->load_resource(e->instance, mime, (uint32_t)len, data, &h);
    if (r) {
        logf_("loading %s failed: %#x", path, r);
        free(data);
        return 0;
    }
    e->res_bufs[e->n_res_bufs++] = data;
    return 1;
}

static int load_resource(atz_engine *e, const char *file, const char *mime) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", e->voice_dir, file);
    return load_resource_path(e, path, mime);
}

static const char *langcode_to_ietf(const char *code) {
    static const struct { const char *code; const char *ietf; } map[] = {
        { "ARW", "ar-001" }, { "CAH", "zh-HK" }, { "CZC", "cs-CZ" },
        { "DAD", "da-DK" }, { "DUB", "nl-BE" }, { "DUN", "nl-NL" },
        { "ENA", "en-AU" }, { "ENE", "en-IE" }, { "ENG", "en-GB" },
        { "ENI", "en-IN" }, { "ENU", "en-US" }, { "ENZ", "en-ZA" },
        { "FIF", "fi-FI" }, { "FRC", "fr-CA" }, { "FRF", "fr-FR" },
        { "GED", "de-DE" }, { "GRG", "el-GR" }, { "HEI", "he-IL" },
        { "HII", "hi-IN" }, { "HUH", "hu-HU" }, { "IDI", "id-ID" },
        { "ITI", "it-IT" }, { "JPJ", "ja-JP" }, { "KOK", "ko-KR" },
        { "MNC", "zh-CN" }, { "MNT", "zh-TW" }, { "NON", "nb-NO" },
        { "PLP", "pl-PL" }, { "PTB", "pt-BR" }, { "PTP", "pt-PT" },
        { "ROR", "ro-RO" }, { "RUR", "ru-RU" }, { "SKS", "sk-SK" },
        { "SPE", "es-ES" }, { "SPM", "es-MX" }, { "SWS", "sv-SE" },
        { "THT", "th-TH" }, { "TRT", "tr-TR" },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (strcasecmp(code, map[i].code) == 0) return map[i].ietf;
    return NULL;
}

static int find_rules_dir(const char *common_dir, const char *lang, char *out, size_t outlen) {
    static const char *fmts[] = {
        "%s/../rules/%s",
        "%s/../../ve2/rules/%s",
        "%s/../../../ios16/TTSResources/rules/%s",
    };
    struct stat st;
    for (size_t i = 0; i < sizeof fmts / sizeof fmts[0]; i++) {
        snprintf(out, outlen, fmts[i], common_dir, lang);
        if (stat(out, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
    }
    return 0;
}

static atz_engine *open_eci(const ve_api *ve, const char *voice_dir, const char *common_dir,
                            char *err, size_t errlen) {
    atz_engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->ve = ve;
    e->voice_dir = strdup(voice_dir);
    e->common_dir = strdup(common_dir ? common_dir : voice_dir);

    char path[1024];
    snprintf(path, sizeof path, "%s/broker.hdr", voice_dir);
    char *xml = read_file(path, NULL);
    if (!xml) {
        snprintf(err, errlen, "cannot read %s", path);
        goto fail;
    }
    char langietf[32];
    tag(xml, "langietf", langietf, sizeof langietf);
    tag(xml, "language", e->info.language, sizeof e->info.language);
    tag(xml, "voice", e->info.voice, sizeof e->info.voice);
    snprintf(e->info.model, sizeof e->info.model, "eloquence");
    e->info.sample_rate = tag_int(xml, "frequencyhz", 11025);
    int dialect = tag_int(xml, "dialect", 0x00010000);
    int ecivoice = tag_int(xml, "ecivoice", 1);
    int headsize = tag_int(xml, "headsize", 50);
    int pitchbase = tag_int(xml, "pitchbase", 65);
    int pitchfluct = tag_int(xml, "pitchfluctuation", 30);
    int roughness = tag_int(xml, "roughness", 0);
    int breathiness = tag_int(xml, "breathiness", 0);
    int vocaltract = tag_int(xml, "vocaltract", 0);
    int speed = tag_int(xml, "speed", 50);
    int volume = tag_int(xml, "volume", 92);
    free(xml);

    e->eci = ve->eci_new_ex(dialect);
    if (!e->eci) {
        snprintf(err, errlen, "eciNewEx(%#x) failed", dialect);
        goto fail;
    }
    ve->eci_register_cb(e->eci, eci_cb, e);
    ve->eci_set_out_buf(e->eci, 2048, e->eci_pcm);
    ve->eci_set_param(e->eci, 1 /* eciInputType */, 0 /* plain text */);
    ve->eci_set_param(e->eci, 5 /* eciSampleRate */, 1 /* 11025 Hz */);
    ve->eci_copy_voice(e->eci, ecivoice, 0);
    ve->eci_set_voice_param(e->eci, 0, 0 /* eciGender */, vocaltract);
    ve->eci_set_voice_param(e->eci, 0, 1 /* eciHeadSize */, headsize);
    ve->eci_set_voice_param(e->eci, 0, 2 /* eciPitchBaseline */, pitchbase);
    ve->eci_set_voice_param(e->eci, 0, 3 /* eciPitchFluctuation */, pitchfluct);
    ve->eci_set_voice_param(e->eci, 0, 4 /* eciRoughness */, roughness);
    ve->eci_set_voice_param(e->eci, 0, 5 /* eciBreathiness */, breathiness);
    ve->eci_set_voice_param(e->eci, 0, 6 /* eciSpeed */, speed);
    ve->eci_set_voice_param(e->eci, 0, 7 /* eciVolume */, volume);
    e->eci_base_speed = speed;
    e->eci_base_pitch = pitchbase;

    if (langietf[0] && ve->eci_new_dict && ve->eci_update_dict && ve->eci_set_dict) {
        static const char *vols[3] = { "main", "root", "abbrv" };
        void *dict = NULL;
        for (int v = 0; v < 3; v++) {
            snprintf(path, sizeof path, "%s/%s_%s.kdict", e->common_dir, langietf, vols[v]);
            FILE *kf = fopen(path, "r");
            if (!kf) continue;
            if (!dict) dict = ve->eci_new_dict(e->eci);
            char line[512];
            while (dict && fgets(line, sizeof line, kf)) {
                size_t l = strlen(line);
                while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
                char *tab = strchr(line, '\t');
                if (!tab || tab == line) continue;
                *tab = 0;
                char *val = tab + 1;
                for (char *q = val; *q; q++) if (*q == '\t') *q = ' ';
                if (*val) ve->eci_update_dict(e->eci, dict, v, line, val);
            }
            fclose(kf);
        }
        if (dict) {
            ve->eci_set_dict(e->eci, dict);
            e->eci_dict = dict;
        }
    }
    return e;
fail:
    free(e->voice_dir);
    free(e->common_dir);
    free(e);
    return NULL;
}

static void mt_clear_queue_locked(atz_engine *e) {
    mt_event *ev = e->mt_head;
    e->mt_head = e->mt_tail = NULL;
    e->mt_queued_frames = 0;
    while (ev) {
        mt_event *next = ev->next;
        free(ev);
        ev = next;
    }
}

static void mt_pcm_cb(void *user, const int16_t *pcm, size_t nframes) {
    atz_engine *e = user;
    if (!e || !nframes) return;
    pthread_mutex_lock(&e->mt_mu);
    while (e->mt_active && !e->stopping && e->mt_queued_frames >= MT_MAX_QUEUED_FRAMES)
        pthread_cond_wait(&e->mt_cv, &e->mt_mu);
    if (!e->mt_active || e->stopping) {
        pthread_mutex_unlock(&e->mt_mu);
        return;
    }
    mt_event *ev = malloc(sizeof *ev + nframes * sizeof(int16_t));
    if (ev) {
        ev->next = NULL;
        ev->is_word = 0;
        ev->nframes = nframes;
        memcpy(ev->pcm, pcm, nframes * sizeof(int16_t));
        if (e->mt_tail) e->mt_tail->next = ev;
        else e->mt_head = ev;
        e->mt_tail = ev;
        e->mt_queued_frames += nframes;
        e->mt_samples_emitted += (uint32_t)nframes;
        pthread_cond_broadcast(&e->mt_cv);
    }
    pthread_mutex_unlock(&e->mt_mu);
}

static void mt_done_cb(void *chan, intptr_t refcon) {
    (void)chan;
    atz_engine *e = (atz_engine *)refcon;
    if (!e) return;
    pthread_mutex_lock(&e->mt_mu);
    e->mt_done = 1;
    pthread_cond_broadcast(&e->mt_cv);
    pthread_mutex_unlock(&e->mt_mu);
}

static void mt_word_cb(void *chan, intptr_t refcon, const void *cfstr, intptr_t loc, intptr_t len) {
    (void)chan; (void)cfstr;
    atz_engine *e = (atz_engine *)refcon;
    if (!e || loc < 0 || len <= 0) return;
    pthread_mutex_lock(&e->mt_mu);
    if (!e->mt_active || e->stopping) {
        pthread_mutex_unlock(&e->mt_mu);
        return;
    }
    mt_event *ev = malloc(sizeof *ev);
    if (ev) {
        ev->next = NULL;
        ev->is_word = 1;
        ev->w_start = (uint32_t)loc;
        ev->w_end = (uint32_t)(loc + len);
        ev->w_sample = e->mt_samples_emitted;
        ev->nframes = 0;
        if (e->mt_tail) e->mt_tail->next = ev;
        else e->mt_head = ev;
        e->mt_tail = ev;
        pthread_cond_broadcast(&e->mt_cv);
    }
    pthread_mutex_unlock(&e->mt_mu);
}

static int mt_set_prop_i64(const ve_api *ve, void *chan, const char *key, int64_t val) {
    void *k = ve->mt_create_str_u8(key);
    void *v = ve->mt_create_num_i64(val);
    int32_t r = ve->mt_set_prop(chan, k, v);
    ve->mt_release(v);
    ve->mt_release(k);
    return r;
}

static int mt_set_prop_f32(const ve_api *ve, void *chan, const char *key, float val) {
    void *k = ve->mt_create_str_u8(key);
    void *v = ve->mt_create_num_f32(val);
    int32_t r = ve->mt_set_prop(chan, k, v);
    ve->mt_release(v);
    ve->mt_release(k);
    return r;
}

static int mt_get_prop_f32(const ve_api *ve, void *chan, const char *key, float *out) {
    void *k = ve->mt_create_str_u8(key);
    const void *v = NULL;
    int32_t r = ve->mt_copy_prop(chan, k, &v);
    ve->mt_release(k);
    if (r != 0 || !v) return 0;
    int ok = ve->mt_get_num_f32(v, out);
    ve->mt_release(v);
    return ok;
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static atz_engine *open_macintalk(const ve_api *ve, const char *voice_dir, const char *common_dir,
                                  char *err, size_t errlen) {
    atz_engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->ve = ve;
    e->voice_dir = strdup(voice_dir);
    e->common_dir = strdup(common_dir ? common_dir : voice_dir);
    pthread_mutex_init(&e->mt_mu, NULL);
    pthread_cond_init(&e->mt_cv, NULL);

    /* Locate VoiceDescription to extract VoiceSpec (creator, id) + default name. */
    static const char *vd_fmts[] = {
        "%s/Resources/VoiceDescription",
        "%s/Contents/Resources/VoiceDescription",
        "%s/Contents/VoiceBundle/Contents/Resources/VoiceDescription",
        "%s/VoiceDescription",
    };
    char vd_path[1024] = "";
    char *vd_data = NULL;
    size_t vd_len = 0;
    for (size_t i = 0; i < sizeof vd_fmts / sizeof vd_fmts[0]; i++) {
        snprintf(vd_path, sizeof vd_path, vd_fmts[i], voice_dir);
        vd_data = read_file(vd_path, &vd_len);
        if (vd_data && vd_len >= 32) break;
        free(vd_data);
        vd_data = NULL;
    }
    if (!vd_data) {
        snprintf(err, errlen, "macintalk: no VoiceDescription in %s", voice_dir);
        goto fail;
    }
    struct { uint32_t creator; uint32_t id; } spec;
    spec.creator = read_be32((const uint8_t *)vd_data + 4);
    spec.id = read_be32((const uint8_t *)vd_data + 8);
    uint8_t plen = (uint8_t)vd_data[16];
    if (plen > sizeof e->info.voice - 1) plen = sizeof e->info.voice - 1;
    if ((size_t)(17 + plen) <= vd_len && plen > 0) {
        memcpy(e->info.voice, vd_data + 17, plen);
        e->info.voice[plen] = 0;
    } else {
        snprintf(e->info.voice, sizeof e->info.voice, "MacinTalk");
    }
    free(vd_data);

    snprintf(e->info.language, sizeof e->info.language, "en-US");
    snprintf(e->info.model, sizeof e->info.model, "macintalk");
    e->info.sample_rate = 22050;

    /* Optional broker.hdr overrides voice display name if present. */
    char hdr_path[1024];
    snprintf(hdr_path, sizeof hdr_path, "%s/broker.hdr", voice_dir);
    char *xml = read_file(hdr_path, NULL);
    if (xml) {
        char tmp[64];
        tag(xml, "voice", tmp, sizeof tmp);
        if (tmp[0]) snprintf(e->info.voice, sizeof e->info.voice, "%s", tmp);
        tag(xml, "language", tmp, sizeof tmp);
        if (tmp[0]) snprintf(e->info.language, sizeof e->info.language, "%s", tmp);
        free(xml);
    }

    /* SpeechDictionary directory must be configured before SEOpenSpeechChannel. */
    ve->mt_set_dict_dir(e->common_dir);

    int32_t r = ve->mt_open(&e->mt_chan);
    if (r != 0 || !e->mt_chan) {
        snprintf(err, errlen, "SEOpenSpeechChannel failed: %d", r);
        goto fail;
    }
    e->mt_bundle = ve->mt_create_bundle(voice_dir, e->info.voice);
    r = ve->mt_use_voice(e->mt_chan, &spec, e->mt_bundle);
    if (r != 0) {
        snprintf(err, errlen, "SEUseVoice(%s, %#x/%u) failed: %d",
                 e->info.voice, spec.creator, spec.id, r);
        goto fail;
    }

    e->mt_base_rate = 180.0f;
    e->mt_base_pitch = 46.0f;
    e->mt_last_rate = 100;
    e->mt_last_pitch = 100;
    float fval = 0.0f;
    if (mt_get_prop_f32(ve, e->mt_chan, "rate", &fval) && fval > 10.0f) e->mt_base_rate = fval;
    if (mt_get_prop_f32(ve, e->mt_chan, "pbas", &fval) && fval > 5.0f)  e->mt_base_pitch = fval;
    logf_("macintalk: opened %s (rate=%.1f pbas=%.1f)", e->info.voice, e->mt_base_rate, e->mt_base_pitch);

    e->mt_sink = ve->mt_create_sink(mt_pcm_cb, e, &e->info.sample_rate);
    mt_set_prop_i64(ve, e->mt_chan, "refc", (int64_t)(uintptr_t)e);
    mt_set_prop_i64(ve, e->mt_chan, "sdcb", (int64_t)(uintptr_t)mt_done_cb);
    mt_set_prop_i64(ve, e->mt_chan, "wccb", (int64_t)(uintptr_t)mt_word_cb);
    mt_set_prop_i64(ve, e->mt_chan, "opax", (int64_t)(uintptr_t)e->mt_sink);

    return e;
fail:
    if (e->mt_chan) ve->mt_close(e->mt_chan);
    if (e->mt_sink) ve->mt_destroy_sink(e->mt_sink);
    if (e->mt_bundle) ve->mt_release(e->mt_bundle);
    pthread_cond_destroy(&e->mt_cv);
    pthread_mutex_destroy(&e->mt_mu);
    free(e->voice_dir);
    free(e->common_dir);
    free(e);
    return NULL;
}

atz_engine *atz_open(const char *engine, const char *voice_dir, const char *common_dir,
                     int use_rules, char *err, size_t errlen) {
    const ve_api *ve = load_api(engine, err, errlen);
    if (!ve) return NULL;
    if (ve->is_macintalk) return open_macintalk(ve, voice_dir, common_dir, err, errlen);
    if (ve->is_eci) return open_eci(ve, voice_dir, common_dir, err, errlen);
    atz_engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->ve = ve;
    if (ve->bridge_open) {
        e->bridge = ve->bridge_open(voice_dir, common_dir, use_rules, &e->info, log_fn, err, errlen);
        if (!e->bridge) {
            free(e);
            return NULL;
        }
        return e;
    }
    e->voice_dir = strdup(voice_dir);
    e->common_dir = strdup(common_dir ? common_dir : voice_dir);
    e->dc.dirs[0] = e->voice_dir;
    e->dc.dirs[1] = e->common_dir;
    e->dc.ndirs = 2;

    char path[1024];
    snprintf(path, sizeof path, "%s/broker.hdr", voice_dir);
    char *hdr = read_file(path, NULL);
    if (!hdr) {
        snprintf(err, errlen, "cannot read %s", path);
        goto fail;
    }
    /* Apple prepends "defaultvoice:<name>\n" to the built-in voices' headers
     * and strips it again before the engine sees the XML. */
    char *xml = hdr;
    if (!strncmp(xml, "defaultvoice:", 13)) {
        char *nl = strchr(xml, '\n');
        xml = nl ? nl + 1 : xml + strlen(xml);
    }
    e->broker = strdup(xml);
    free(hdr);

    char hz[32];
    tag(e->broker, "language", e->info.language, sizeof e->info.language);
    tag(e->broker, "voice", e->info.voice, sizeof e->info.voice);
    tag(e->broker, "voicemodel", e->info.model, sizeof e->info.model);
    tag(e->broker, "frequencyhz", hz, sizeof hz);
    e->info.sample_rate = atoi(hz);
    if (!e->info.sample_rate && ve->is_ve2) e->info.sample_rate = 22050;
    if (!e->info.language[0] || !e->info.voice[0] || !e->info.sample_rate) {
        snprintf(err, errlen, "%s lacks language, voice or frequencyhz", path);
        goto fail;
    }

    char langietf[32];
    tag(e->broker, "langietf", langietf, sizeof langietf);
    for (char *p = langietf; *p; p++) if (*p == '_') *p = '-';
    if (!langietf[0]) {
        char langcode[16];
        tag(e->broker, "langcode", langcode, sizeof langcode);
        const char *mapped = langcode[0] ? langcode_to_ietf(langcode) : NULL;
        if (mapped) snprintf(langietf, sizeof langietf, "%s", mapped);
    }
    char rules_dir[1024] = "";
    if (use_rules && langietf[0] && find_rules_dir(e->common_dir, langietf, rules_dir, sizeof rules_dir)) {
        char upath[1088];
        struct stat st;
        snprintf(upath, sizeof upath, "%s/user.rules", rules_dir);
        if (stat(upath, &st) == 0 && st.st_size > 0)
            e->dc.skip_user_rules = 1;
    }

    ve_err r;
    if (ve->is_ve2) {
        ve2_install inst = {
            .format_version = 0x0520,
            .broker_info = e->broker,
            .heap_if = &ve2_heap,
            .critsec_if = &ve2_critsec,
            .stream_if = &ve2_stream,
            .mapping_if = &ve2_mapping,
            .data_class = &e->dc,
            .thread_if = &ve2_thread_ops,
            .sem_if = &ve2_sem_ops,
        };
        r = e->ve->ve2_initialize(&inst, &e->speech);
    } else {
        ve_install inst = {
            .format_version = 0x0520,
            .broker_info = e->broker,
            .heap_if = &heap_if,
            .critsec_if = &critsec_if,
            .stream_if = &stream_if,
            .mapping_if = &mapping_if,
            .data_class = &e->dc,
        };
        r = e->ve->initialize(&inst, &e->speech);
    }
    if (r) {
        snprintf(err, errlen, "ve_ttsInitialize: %#x", r);
        goto fail;
    }
    r = ve->is_ve2
        ? e->ve->ve2_open(e->speech, NULL, NULL, &e->instance)
        : e->ve->open(e->speech, NULL, NULL, &e->instance, NULL);
    if (r) {
        snprintf(err, errlen, "ve_ttsOpen: %#x", r);
        e->ve->uninitialize(e->speech);
        e->speech.data = NULL;
        goto fail;
    }

    ve_param p[4];
    if (ve->is_ve2) {
        set_string(&p[0], VE2_PARAM_LANGUAGE, e->info.language);
        set_value(&p[1], VE2_PARAM_TYPE_OF_CHAR, 1);
        r = e->ve->set_params(e->instance, p, 2);
        if (r) {
            snprintf(err, errlen, "setting language: %#x", r);
            goto fail_open;
        }
    } else {
        set_string(&p[0], VE_PARAM_LANGUAGE, e->info.language);
        set_string(&p[1], VE_PARAM_VOICE, e->info.voice);
        set_value(&p[2], VE_PARAM_FREQUENCY, (uint16_t)(e->info.sample_rate / 1000));
        set_value(&p[3], VE_PARAM_TYPE_OF_CHAR, 1);
        r = e->ve->set_params(e->instance, p, 4);
        if (r) {
            snprintf(err, errlen, "setting language and voice: %#x", r);
            goto fail_open;
        }
        if (e->info.model[0]) {
            set_string(&p[0], VE_PARAM_VOICE_MODEL, e->info.model);
            r = e->ve->set_params(e->instance, p, 1);
            if (r) logf_("setting voice model %s: %#x", e->info.model, r);
        }
    }

    load_resource(e, "apdb.dat", "application/x-vocalizer-activeprompt-db;mode=automatic");
    load_resource(e, "vocalizer-user-dict.dat", "application/edct-bin-dictionary");
    load_resource(e, "vocalizer-override-rules.dat", "application/x-vocalizer-rettt+text");
    load_resource(e, "vocalizer-user-rules.dat", "application/x-vocalizer-rettt+text");

    int loaded_rules = 0;
    if (use_rules && rules_dir[0]) {
        char rpath[1088];
        snprintf(rpath, sizeof rpath, "%s/userdct.dat", rules_dir);
        load_resource_path(e, rpath, "application/edct-bin-dictionary");
        snprintf(rpath, sizeof rpath, "%s/override.rules", rules_dir);
        load_resource_path(e, rpath, "application/x-vocalizer-rettt+text");
        snprintf(rpath, sizeof rpath, "%s/user.rules", rules_dir);
        loaded_rules = load_resource_path(e, rpath, "application/x-vocalizer-rettt+text");
        if (strstr(e->info.model, "bet2") || strstr(e->info.model, "bet3") || strstr(e->info.model, "bet4")) {
            snprintf(rpath, sizeof rpath, "%s/compact.rules", rules_dir);
            load_resource_path(e, rpath, "application/x-vocalizer-rettt+text");
        }
    }
    if (!loaded_rules)
        load_resource(e, "user_rules.txt", "application/x-vocalizer-rettt+text");

    ve_outdevice dev = { e, ve->is_ve2 ? notify_ve2 : notify };
    r = e->ve->set_out_device(e->instance, &dev);
    if (r) {
        snprintf(err, errlen, "ve_ttsSetOutDevice: %#x", r);
        goto fail_open;
    }
    return e;

fail_open:
    e->ve->close(e->instance);
    e->ve->uninitialize(e->speech);
    e->speech.data = NULL;
fail:
    free(e->broker);
    free(e->voice_dir);
    free(e->common_dir);
    for (int i = 0; i < e->n_res_bufs; i++) free(e->res_bufs[i]);
    free(e);
    return NULL;
}

const atz_voice_info *atz_info(const atz_engine *e) { return &e->info; }

static uint16_t clamp(int v, int lo, int hi) { return (uint16_t)(v < lo ? lo : v > hi ? hi : v); }

// Volume stays at the engine default: the voices are levelled for it, 100
// drives them into clipping, and Android scales the stream volume itself.
int atz_set_prosody(atz_engine *e, int rate, int pitch) {
    if (e->bridge) return e->ve->bridge_prosody(e->bridge, rate, pitch);
    if (e->mt_chan) {
        int r = rate < 50 ? 50 : rate > 400 ? 400 : rate;
        int p = pitch < 50 ? 50 : pitch > 200 ? 200 : pitch;
        if (r != e->mt_last_rate) {
            float wpm = e->mt_base_rate * ((float)r / 100.0f);
            if (wpm < 60.0f) wpm = 60.0f; else if (wpm > 800.0f) wpm = 800.0f;
            mt_set_prop_f32(e->ve, e->mt_chan, "rate", wpm);
            e->mt_last_rate = r;
        }
        if (p != e->mt_last_pitch) {
            float pf = (float)p / 100.0f;
            float semi = pf >= 1.0f ? (pf - 1.0f) * 12.0f : (pf - 1.0f) * 24.0f;
            float pbas = e->mt_base_pitch + semi;
            if (pbas < 12.0f) pbas = 12.0f; else if (pbas > 108.0f) pbas = 108.0f;
            mt_set_prop_f32(e->ve, e->mt_chan, "pbas", pbas);
            e->mt_last_pitch = p;
        }
        return 0;
    }
    if (e->eci) {
        int r = rate < 50 ? 50 : rate > 400 ? 400 : rate;
        int p = pitch < 50 ? 50 : pitch > 200 ? 200 : pitch;
        int sp = (e->eci_base_speed * r + 50) / 100;
        int pi = (e->eci_base_pitch * p + 50) / 100;
        if (sp < 0) sp = 0; else if (sp > 250) sp = 250;
        if (pi < 0) pi = 0; else if (pi > 100) pi = 100;
        e->ve->eci_set_voice_param(e->eci, 0, 6 /* eciSpeed */, sp);
        e->ve->eci_set_voice_param(e->eci, 0, 2 /* eciPitchBaseline */, pi);
        return 0;
    }
    ve_param p[2];
    if (e->ve->is_ve2) {
        set_value(&p[0], VE2_PARAM_SPEECHRATE, clamp(rate, 50, 400));
        set_value(&p[1], VE2_PARAM_PITCH, clamp(pitch, 50, 200));
        ve_err r = e->ve->set_params(e->instance, p, 2);
        if (r == VE2_E_NOTIMPL) {
            r = e->ve->set_params(e->instance, p, 1);
            if (r == VE2_E_NOTIMPL) r = VE_OK;
        }
        return (int)r;
    }
    set_value(&p[0], VE_PARAM_SPEECHRATE, clamp(rate, 50, 400));
    set_value(&p[1], VE_PARAM_PITCH, clamp(pitch, 50, 200));
    return (int)e->ve->set_params(e->instance, p, 2);
}

static char *utf16_to_eci(const uint16_t *text, size_t len) {
    char *out = malloc(len * 3 + 1);
    if (!out) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        uint16_t c = text[i];
        if (c == 0x2018 || c == 0x2019) { out[n++] = '\''; }
        else if (c == 0x201C || c == 0x201D || c == 0x201E) { out[n++] = '"'; }
        else if (c == 0x2013 || c == 0x2014) { out[n++] = '-'; }
        else if (c == 0x2026) { out[n++] = '.'; out[n++] = '.'; out[n++] = '.'; }
        else if (c == 0x00A0) { out[n++] = ' '; }
        else if (c == 0x20AC) { out[n++] = (char)0x80; }
        else if (c == 0x0152) { out[n++] = (char)0x8C; }
        else if (c == 0x0153) { out[n++] = (char)0x9C; }
        else if (c == '`') { out[n++] = ' '; }
        else if (c >= 0x20 && c <= 0xFF) { out[n++] = (char)c; }
        else if (c == '\n' || c == '\r' || c == '\t') { out[n++] = (char)c; }
        else { out[n++] = ' '; }
    }
    out[n] = 0;
    return out;
}

uint32_t atz_speak(atz_engine *e, const uint16_t *text, size_t len,
                   atz_pcm_cb on_pcm, atz_word_cb on_word, void *user) {
    // The engine rejects empty text, and fails the whole utterance on any
    // UTF-16 surrogate, so one emoji would silence the sentence around it.
    // Blanking surrogates keeps the indices that word marks refer to.
    if (!len) return 0;
    if (e->mt_chan) {
        uint16_t *clean = malloc(len * sizeof *clean);
        if (!clean) return VE_E_NOMEM;
        for (size_t i = 0; i < len; i++)
            clean[i] = text[i] >= 0xD800 && text[i] <= 0xDFFF ? ' ' : text[i];
        void *cfstr = e->ve->mt_create_str_u16(clean, len);
        free(clean);
        if (!cfstr) return VE_E_NOMEM;

        pthread_mutex_lock(&e->mt_mu);
        mt_clear_queue_locked(e);
        e->mt_done = 0;
        e->mt_active = 1;
        e->mt_samples_emitted = 0;
        e->stopping = 0;
        pthread_mutex_unlock(&e->mt_mu);

        int32_t r = e->ve->mt_speak(e->mt_chan, cfstr, NULL);
        if (r == 0) {
            int stop_sent = 0;
            for (;;) {
                pthread_mutex_lock(&e->mt_mu);
                while (!e->mt_head && !e->mt_done && !e->stopping)
                    pthread_cond_wait(&e->mt_cv, &e->mt_mu);
                if (e->stopping) {
                    mt_clear_queue_locked(e);
                    pthread_cond_broadcast(&e->mt_cv);
                    int done = e->mt_done;
                    pthread_mutex_unlock(&e->mt_mu);
                    if (!stop_sent) {
                        stop_sent = 1;
                        e->ve->mt_stop(e->mt_chan, 0);
                    }
                    if (done) break;
                    pthread_mutex_lock(&e->mt_mu);
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 500000000L;
                    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                    while (!e->mt_done) {
                        if (pthread_cond_timedwait(&e->mt_cv, &e->mt_mu, &ts) == ETIMEDOUT) break;
                    }
                    pthread_mutex_unlock(&e->mt_mu);
                    break;
                }
                mt_event *ev = e->mt_head;
                if (ev) {
                    e->mt_head = ev->next;
                    if (!e->mt_head) e->mt_tail = NULL;
                    if (!ev->is_word) {
                        e->mt_queued_frames -= ev->nframes;
                        pthread_cond_broadcast(&e->mt_cv);
                    }
                    pthread_mutex_unlock(&e->mt_mu);
                    if (ev->is_word) {
                        if (on_word) on_word(user, ev->w_start, ev->w_end, ev->w_sample);
                    } else if (on_pcm && on_pcm(user, ev->pcm, ev->nframes)) {
                        pthread_mutex_lock(&e->mt_mu);
                        e->stopping = 1;
                        pthread_cond_broadcast(&e->mt_cv);
                        pthread_mutex_unlock(&e->mt_mu);
                    }
                    free(ev);
                    continue;
                }
                pthread_mutex_unlock(&e->mt_mu);
                break;
            }
        }
        pthread_mutex_lock(&e->mt_mu);
        e->mt_active = 0;
        mt_clear_queue_locked(e);
        pthread_cond_broadcast(&e->mt_cv);
        pthread_mutex_unlock(&e->mt_mu);
        e->ve->mt_release(cfstr);
        return r < 0 ? (uint32_t)(-r) : 0;
    }
    if (e->eci) {
        char *latin1 = utf16_to_eci(text, len);
        if (!latin1) return VE_E_NOMEM;
        e->on_pcm = on_pcm;
        e->on_word = on_word;
        e->user = user;
        e->stopping = 0;
        e->ve->eci_clear_input(e->eci);
        e->ve->eci_add_text(e->eci, latin1);
        e->ve->eci_synthesize(e->eci);
        e->ve->eci_synchronize(e->eci);
        if (e->stopping) {
            e->ve->eci_stop(e->eci);
            e->ve->eci_clear_input(e->eci);
        }
        free(latin1);
        e->on_pcm = NULL;
        e->on_word = NULL;
        return 0;
    }
    uint16_t *clean = malloc(len * sizeof *clean);
    if (!clean) return VE_E_NOMEM;
    for (size_t i = 0; i < len; i++)
        clean[i] = text[i] >= 0xD800 && text[i] <= 0xDFFF ? ' ' : text[i];
    if (e->bridge) {
        uint32_t r = e->ve->bridge_speak(e->bridge, clean, len, on_pcm, on_word, user);
        free(clean);
        return r;
    }
    e->on_pcm = on_pcm;
    e->on_word = on_word;
    e->user = user;
    e->stopping = 0;
    ve_err r;
    if (e->ve->is_ve2) {
        ve2_intext in = { 0, len * 2, clean };
        r = e->ve->ve2_speak(e->instance, &in);
    } else {
        ve_intext in = { 0, (uint32_t)(len * 2), clean };
        r = e->ve->speak(e->instance, &in);
    }
    free(clean);
    e->on_pcm = NULL;
    e->on_word = NULL;
    if (r == VE_E_STOPPED || r == VE2_E_STOPPED || (r && e->stopping)) return 0;
    return r;
}

void atz_stop(atz_engine *e) {
    if (e->bridge) {
        e->ve->bridge_stop(e->bridge);
        return;
    }
    e->stopping = 1;
    if (e->mt_chan) {
        pthread_mutex_lock(&e->mt_mu);
        e->stopping = 1;
        pthread_cond_broadcast(&e->mt_cv);
        pthread_mutex_unlock(&e->mt_mu);
        return;
    }
    if (e->eci) {
        e->ve->eci_stop(e->eci);
        return;
    }
    e->ve->stop(e->instance);
}

void atz_close(atz_engine *e) {
    if (!e) return;
    if (e->bridge) {
        e->ve->bridge_close(e->bridge);
        free(e);
        return;
    }
    if (e->mt_chan) {
        pthread_mutex_lock(&e->mt_mu);
        e->stopping = 1;
        e->mt_active = 0;
        mt_clear_queue_locked(e);
        pthread_cond_broadcast(&e->mt_cv);
        pthread_mutex_unlock(&e->mt_mu);
        e->ve->mt_close(e->mt_chan);
        e->mt_chan = NULL;
        if (e->mt_sink) e->ve->mt_destroy_sink(e->mt_sink);
        if (e->mt_bundle) e->ve->mt_release(e->mt_bundle);
        mt_clear_queue_locked(e);
        pthread_cond_destroy(&e->mt_cv);
        pthread_mutex_destroy(&e->mt_mu);
        free(e->voice_dir);
        free(e->common_dir);
        free(e);
        return;
    }
    if (e->eci) {
        if (e->eci_dict && e->ve->eci_delete_dict) e->ve->eci_delete_dict(e->eci, e->eci_dict);
        e->ve->eci_delete(e->eci);
        free(e->voice_dir);
        free(e->common_dir);
        free(e);
        return;
    }
    e->ve->close(e->instance);
    e->ve->uninitialize(e->speech);
    free(e->broker);
    free(e->voice_dir);
    free(e->common_dir);
    for (int i = 0; i < e->n_res_bufs; i++) free(e->res_bufs[i]);
    free(e);
}
