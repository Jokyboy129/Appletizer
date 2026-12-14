#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef HAVE_FAAD2
#include <neaacdec.h>
#endif

#define MT_EXPORT __attribute__((visibility("default")))

/* ============================================================================
 * 1. Darwin ABI wrappers (stat, fcntl, mlock, pthread)
 * ========================================================================== */

struct darwin_stat {
    int32_t  st_dev;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint64_t st_ino;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t  st_rdev;
    int32_t  _pad0;
    struct timespec st_atimespec;
    struct timespec st_mtimespec;
    struct timespec st_ctimespec;
    struct timespec st_birthtimespec;
    int64_t  st_size;
    int64_t  st_blocks;
    int32_t  st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t  st_lspare;
    int64_t  st_qspare[2];
};

static void stat_to_darwin(const struct stat *src, struct darwin_stat *dst) {
    memset(dst, 0, sizeof *dst);
    dst->st_dev          = (int32_t)src->st_dev;
    dst->st_mode         = (uint16_t)src->st_mode;
    dst->st_nlink        = (uint16_t)src->st_nlink;
    dst->st_ino          = (uint64_t)src->st_ino;
    dst->st_uid          = (uint32_t)src->st_uid;
    dst->st_gid          = (uint32_t)src->st_gid;
    dst->st_rdev         = (int32_t)src->st_rdev;
    dst->st_atimespec    = src->st_atim;
    dst->st_mtimespec    = src->st_mtim;
    dst->st_ctimespec    = src->st_ctim;
    dst->st_birthtimespec = src->st_ctim;
    dst->st_size         = (int64_t)src->st_size;
    dst->st_blocks       = (int64_t)src->st_blocks;
    dst->st_blksize      = (int32_t)src->st_blksize;
}

MT_EXPORT int m2e_darwin_stat(const char *path, struct darwin_stat *dst) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (dst) stat_to_darwin(&st, dst);
    return 0;
}

MT_EXPORT int m2e_darwin_fstat(int fd, struct darwin_stat *dst) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    if (dst) stat_to_darwin(&st, dst);
    return 0;
}

MT_EXPORT int m2e_darwin_lstat(const char *path, struct darwin_stat *dst) {
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (dst) stat_to_darwin(&st, dst);
    return 0;
}

MT_EXPORT int m2e_darwin_fcntl(int fd, int cmd) {
    /* Darwin-specific caching/advisory commands (F_RDADVISE=44, F_RDAHEAD=45, F_NOCACHE=48) */
    if (cmd >= 40) return 0;
    if (cmd == F_GETFD || cmd == F_GETFL) return fcntl(fd, cmd);
    return 0;
}

MT_EXPORT int m2e_darwin_mlock(const void *addr, size_t len) {
    (void)addr; (void)len;
    return 0;
}

MT_EXPORT int m2e_darwin_munlock(const void *addr, size_t len) {
    (void)addr; (void)len;
    return 0;
}

/* Darwin static initializers have magic signatures in their first 8 bytes. */
#define DARWIN_MUTEX_SIG_INIT 0x32AAABA7ULL
#define DARWIN_COND_SIG_INIT  0x3CB0B1BBULL
#define DARWIN_ONCE_SIG_INIT  0x30B1BCBAULL
#define DARWIN_ONCE_DONE      0x444F4E455F4F4E43ULL

static pthread_mutex_t g_lazy_init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_pthread_once_lock = PTHREAD_MUTEX_INITIALIZER;

MT_EXPORT int m2e_darwin_pthread_once(void *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    volatile uint64_t *slot = (volatile uint64_t *)once_control;
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) == DARWIN_ONCE_DONE) return 0;
    pthread_mutex_lock(&g_pthread_once_lock);
    if (__atomic_load_n(slot, __ATOMIC_RELAXED) != DARWIN_ONCE_DONE) {
        init_routine();
        __atomic_store_n(slot, DARWIN_ONCE_DONE, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_pthread_once_lock);
    return 0;
}

static void ensure_mutex_inited(pthread_mutex_t *m) {
    if (*(volatile uint64_t *)m == DARWIN_MUTEX_SIG_INIT) {
        pthread_mutex_lock(&g_lazy_init_lock);
        if (*(volatile uint64_t *)m == DARWIN_MUTEX_SIG_INIT) {
            memset(m, 0, sizeof *m);
            pthread_mutex_init(m, NULL);
        }
        pthread_mutex_unlock(&g_lazy_init_lock);
    }
}

static void ensure_cond_inited(pthread_cond_t *c) {
    if (*(volatile uint64_t *)c == DARWIN_COND_SIG_INIT) {
        pthread_mutex_lock(&g_lazy_init_lock);
        if (*(volatile uint64_t *)c == DARWIN_COND_SIG_INIT) {
            memset(c, 0, sizeof *c);
            pthread_cond_init(c, NULL);
        }
        pthread_mutex_unlock(&g_lazy_init_lock);
    }
}

MT_EXPORT int m2e_darwin_pthread_mutexattr_init(pthread_mutexattr_t *a) {
    return pthread_mutexattr_init(a);
}

MT_EXPORT int m2e_darwin_pthread_mutexattr_settype(pthread_mutexattr_t *a, int darwin_type) {
    int t = PTHREAD_MUTEX_NORMAL;
    if (darwin_type == 1) t = PTHREAD_MUTEX_ERRORCHECK;
    else if (darwin_type == 2) t = PTHREAD_MUTEX_RECURSIVE;
    return pthread_mutexattr_settype(a, t);
}

MT_EXPORT int m2e_darwin_pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
    memset(m, 0, sizeof *m);
    return pthread_mutex_init(m, a);
}

MT_EXPORT int m2e_darwin_pthread_mutex_destroy(pthread_mutex_t *m) {
    if (*(volatile uint64_t *)m == DARWIN_MUTEX_SIG_INIT) return 0;
    return pthread_mutex_destroy(m);
}

MT_EXPORT int m2e_darwin_pthread_mutex_lock(pthread_mutex_t *m) {
    ensure_mutex_inited(m);
    return pthread_mutex_lock(m);
}

MT_EXPORT int m2e_darwin_pthread_mutex_trylock(pthread_mutex_t *m) {
    ensure_mutex_inited(m);
    return pthread_mutex_trylock(m);
}

MT_EXPORT int m2e_darwin_pthread_mutex_unlock(pthread_mutex_t *m) {
    ensure_mutex_inited(m);
    return pthread_mutex_unlock(m);
}

MT_EXPORT int m2e_darwin_pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
    memset(c, 0, sizeof *c);
    return pthread_cond_init(c, a);
}

MT_EXPORT int m2e_darwin_pthread_cond_destroy(pthread_cond_t *c) {
    if (*(volatile uint64_t *)c == DARWIN_COND_SIG_INIT) return 0;
    return pthread_cond_destroy(c);
}

MT_EXPORT int m2e_darwin_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    ensure_cond_inited(c);
    ensure_mutex_inited(m);
    return pthread_cond_wait(c, m);
}

MT_EXPORT int m2e_darwin_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m,
                                                const struct timespec *abstime) {
    ensure_cond_inited(c);
    ensure_mutex_inited(m);
    int r = pthread_cond_timedwait(c, m, abstime);
    if (r == ETIMEDOUT) return 60; /* Darwin ETIMEDOUT */
    return r;
}

MT_EXPORT int m2e_darwin_pthread_cond_signal(pthread_cond_t *c) {
    ensure_cond_inited(c);
    return pthread_cond_signal(c);
}

MT_EXPORT int m2e_darwin_pthread_cond_broadcast(pthread_cond_t *c) {
    ensure_cond_inited(c);
    return pthread_cond_broadcast(c);
}

/* ============================================================================
 * 2. Darwin libc helpers
 * ========================================================================== */

MT_EXPORT double __exp10(double x) {
    return pow(10.0, x);
}

MT_EXPORT int __maskrune_l(int c, unsigned long f, void *loc) {
    (void)loc;
    if (c < 0 || c > 255) return 0;
    unsigned long r = 0;
    if (isalpha(c))  r |= 0x00000100UL;
    if (iscntrl(c))  r |= 0x00000200UL;
    if (isdigit(c))  r |= 0x00000400UL;
    if (isgraph(c))  r |= 0x00000800UL;
    if (islower(c))  r |= 0x00001000UL;
    if (ispunct(c))  r |= 0x00002000UL;
    if (isspace(c))  r |= 0x00004000UL;
    if (isupper(c))  r |= 0x00008000UL;
    if (isxdigit(c)) r |= 0x00010000UL;
    if (isblank(c))  r |= 0x00020000UL;
    if (isprint(c))  r |= 0x00040000UL;
    return (int)(r & f);
}

MT_EXPORT int ___toupper_l(int c, void *loc) {
    (void)loc;
    return (c >= 0 && c <= 255) ? toupper(c) : c;
}

MT_EXPORT void __assert_rtn(const char *func, const char *file, int line, const char *expr) {
    fprintf(stderr, "macintalk assert failed: %s:%d (%s): %s\n",
            file ? file : "?", line, func ? func : "?", expr ? expr : "?");
    abort();
}

#ifndef __ANDROID__
typedef struct {
    void *cookie;
    int (*readfn)(void *, char *, int);
    int (*writefn)(void *, const char *, int);
    int64_t (*seekfn)(void *, int64_t, int);
    int (*closefn)(void *);
} funopen_ctx;

static ssize_t fo_read(void *c, char *buf, size_t n) {
    funopen_ctx *x = c;
    return x->readfn ? x->readfn(x->cookie, buf, (int)n) : -1;
}
static ssize_t fo_write(void *c, const char *buf, size_t n) {
    funopen_ctx *x = c;
    return x->writefn ? x->writefn(x->cookie, buf, (int)n) : -1;
}
static int fo_seek(void *c, off64_t *pos, int whence) {
    funopen_ctx *x = c;
    if (!x->seekfn) return -1;
    int64_t r = x->seekfn(x->cookie, (int64_t)*pos, whence);
    if (r < 0) return -1;
    *pos = (off64_t)r;
    return 0;
}
static int fo_close(void *c) {
    funopen_ctx *x = c;
    int r = x->closefn ? x->closefn(x->cookie) : 0;
    free(x);
    return r;
}

MT_EXPORT FILE *funopen(const void *cookie,
                        int (*readfn)(void *, char *, int),
                        int (*writefn)(void *, const char *, int),
                        int64_t (*seekfn)(void *, int64_t, int),
                        int (*closefn)(void *)) {
    funopen_ctx *x = calloc(1, sizeof *x);
    if (!x) return NULL;
    x->cookie = (void *)cookie;
    x->readfn = readfn;
    x->writefn = writefn;
    x->seekfn = seekfn;
    x->closefn = closefn;
    cookie_io_functions_t io = {
        readfn ? fo_read : NULL,
        writefn ? fo_write : NULL,
        seekfn ? fo_seek : NULL,
        fo_close,
    };
    const char *mode = (readfn && writefn) ? "r+" : (writefn ? "w" : "r");
    FILE *f = fopencookie(x, mode, io);
    if (!f) free(x);
    return f;
}
#endif

/* ============================================================================
 * 3. Apple Blocks + minimal libdispatch
 * ========================================================================== */

MT_EXPORT void *_NSConcreteGlobalBlock[32];
MT_EXPORT void *_NSConcreteStackBlock[32];

struct block_descriptor_1 {
    unsigned long reserved;
    unsigned long size;
    void (*copy_helper)(void *dst, void *src);
    void (*dispose_helper)(void *src);
};

struct block_layout {
    void *isa;
    int32_t flags;
    int32_t reserved;
    void (*invoke)(void *, ...);
    struct block_descriptor_1 *descriptor;
};

#define BLOCK_IS_GLOBAL      (1 << 28)
#define BLOCK_HAS_COPY_DISP  (1 << 25)
#define BLOCK_NEEDS_FREE     (1 << 24)

MT_EXPORT void *_Block_copy(const void *arg) {
    if (!arg) return NULL;
    struct block_layout *b = (struct block_layout *)arg;
    if ((b->flags & BLOCK_IS_GLOBAL) || b->isa == (void *)&_NSConcreteGlobalBlock)
        return b;
    if (b->flags & BLOCK_NEEDS_FREE) {
        __sync_fetch_and_add(&b->flags, 2);
        return b;
    }
    size_t sz = (b->descriptor && b->descriptor->size >= sizeof(*b))
                    ? b->descriptor->size : sizeof(*b);
    struct block_layout *cp = malloc(sz);
    if (!cp) return NULL;
    memcpy(cp, b, sz);
    cp->flags = (b->flags & ~0xFFFF) | BLOCK_NEEDS_FREE | 2;
    if ((b->flags & BLOCK_HAS_COPY_DISP) && b->descriptor && b->descriptor->copy_helper)
        b->descriptor->copy_helper(cp, b);
    return cp;
}

MT_EXPORT void _Block_release(const void *arg) {
    if (!arg) return;
    struct block_layout *b = (struct block_layout *)arg;
    if ((b->flags & BLOCK_IS_GLOBAL) || b->isa == (void *)&_NSConcreteGlobalBlock)
        return;
    if (!(b->flags & BLOCK_NEEDS_FREE)) return;
    int32_t old = __sync_fetch_and_sub(&b->flags, 2);
    if ((old & 0xFFFE) <= 2) {
        if ((b->flags & BLOCK_HAS_COPY_DISP) && b->descriptor && b->descriptor->dispose_helper)
            b->descriptor->dispose_helper(b);
        free(b);
    }
}

MT_EXPORT void _Block_object_dispose(const void *obj, int flags) {
    if (!obj) return;
    if (flags == 7) _Block_release(obj);
}

static pthread_mutex_t g_once_lock = PTHREAD_MUTEX_INITIALIZER;

MT_EXPORT void dispatch_once(intptr_t *pred, void *block) {
    if (__atomic_load_n(pred, __ATOMIC_ACQUIRE) == -1) return;
    pthread_mutex_lock(&g_once_lock);
    if (*pred != -1) {
        struct block_layout *b = (struct block_layout *)block;
        if (b && b->invoke) ((void (*)(void *))b->invoke)(b);
        __atomic_store_n(pred, -1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_once_lock);
}

MT_EXPORT uint64_t _dispatch_source_type_timer = 1;

typedef struct dq_item {
    void (*fn)(void *);
    void *ctx;
    struct dq_item *next;
} dq_item;

enum { DOBJ_QUEUE = 1, DOBJ_SOURCE = 2 };

typedef struct dispatch_obj {
    int kind;
    atomic_int rc;
} dispatch_obj;

typedef struct dispatch_source_s dispatch_source_s;

typedef struct dispatch_queue_s {
    dispatch_obj base;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t tid;
    int started;
    int stopped;
    int immortal;
    dq_item *head;
    dq_item *tail;
    dispatch_source_s *timer;
} dispatch_queue_s;

struct dispatch_source_s {
    dispatch_obj base;
    dispatch_queue_s *target;
    void *ctx;
    void (*handler)(void *);
    int resumed;
    int armed;
    struct timespec deadline; /* CLOCK_REALTIME */
};

static void *dq_worker(void *arg) {
    dispatch_queue_s *q = arg;
    for (;;) {
        pthread_mutex_lock(&q->mu);
        for (;;) {
            if (q->head) break;
            if (q->timer && q->timer->resumed && q->timer->armed) {
                struct timespec now;
                clock_gettime(CLOCK_REALTIME, &now);
                struct timespec dl = q->timer->deadline;
                if (now.tv_sec > dl.tv_sec ||
                    (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec)) {
                    void (*fn)(void *) = q->timer->handler;
                    void *ctx = q->timer->ctx;
                    q->timer->armed = 0;
                    pthread_mutex_unlock(&q->mu);
                    if (fn) fn(ctx);
                    pthread_mutex_lock(&q->mu);
                    continue;
                }
                if (q->stopped) break;
                pthread_cond_timedwait(&q->cv, &q->mu, &dl);
                continue;
            }
            if (q->stopped) break;
            pthread_cond_wait(&q->cv, &q->mu);
        }
        dq_item *it = q->head;
        if (it) {
            q->head = it->next;
            if (!q->head) q->tail = NULL;
            pthread_mutex_unlock(&q->mu);
            it->fn(it->ctx);
            free(it);
            continue;
        }
        int done = q->stopped;
        pthread_mutex_unlock(&q->mu);
        if (done) break;
    }
    if (atomic_load(&q->base.rc) <= 0) {
        pthread_cond_destroy(&q->cv);
        pthread_mutex_destroy(&q->mu);
        free(q);
    }
    return NULL;
}

static void dq_ensure_started(dispatch_queue_s *q) {
    pthread_mutex_lock(&q->mu);
    if (!q->started) {
        q->started = 1;
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
            pthread_create(&q->tid, &attr, dq_worker, q);
            pthread_attr_destroy(&attr);
        } else {
            pthread_create(&q->tid, NULL, dq_worker, q);
        }
    }
    pthread_mutex_unlock(&q->mu);
}

static dispatch_queue_s *dq_new(int immortal) {
    dispatch_queue_s *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->base.kind = DOBJ_QUEUE;
    atomic_init(&q->base.rc, 1);
    q->immortal = immortal;
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->cv, NULL);
    return q;
}

MT_EXPORT void *dispatch_workloop_create_inactive(const char *label) {
    (void)label;
    return dq_new(0);
}

MT_EXPORT void dispatch_activate(void *obj) {
    if (!obj) return;
    dispatch_obj *o = obj;
    if (o->kind == DOBJ_QUEUE) dq_ensure_started((dispatch_queue_s *)o);
}

MT_EXPORT void dispatch_set_qos_class_fallback(void *obj, int qos) { (void)obj; (void)qos; }
MT_EXPORT void dispatch_workloop_set_scheduler_priority(void *obj, int p, int flags) {
    (void)obj; (void)p; (void)flags;
}

MT_EXPORT void *dispatch_queue_create(const char *label, void *attr) {
    (void)label; (void)attr;
    dispatch_queue_s *q = dq_new(0);
    if (q) dq_ensure_started(q);
    return q;
}

static dispatch_queue_s *g_global_queue = NULL;
static pthread_mutex_t g_global_q_lock = PTHREAD_MUTEX_INITIALIZER;

MT_EXPORT void *dispatch_get_global_queue(intptr_t id, uintptr_t flags) {
    (void)id; (void)flags;
    pthread_mutex_lock(&g_global_q_lock);
    if (!g_global_queue) {
        g_global_queue = dq_new(1);
        dq_ensure_started(g_global_queue);
    }
    pthread_mutex_unlock(&g_global_q_lock);
    return g_global_queue;
}

MT_EXPORT void dispatch_async_f(void *qobj, void *ctx, void (*fn)(void *)) {
    if (!qobj || !fn) return;
    dispatch_queue_s *q = qobj;
    dq_ensure_started(q);
    dq_item *it = malloc(sizeof *it);
    if (!it) return;
    it->fn = fn;
    it->ctx = ctx;
    it->next = NULL;
    pthread_mutex_lock(&q->mu);
    if (q->tail) q->tail->next = it;
    else q->head = it;
    q->tail = it;
    pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->mu);
}

static void invoke_block_and_release(void *ctx) {
    struct block_layout *b = ctx;
    if (b && b->invoke) ((void (*)(void *))b->invoke)(b);
    _Block_release(b);
}

MT_EXPORT void dispatch_async(void *qobj, void *block) {
    if (!qobj || !block) return;
    void *cp = _Block_copy(block);
    if (!cp) return;
    dispatch_async_f(qobj, cp, invoke_block_and_release);
}

MT_EXPORT void *dispatch_source_create(void *type, uintptr_t handle, uintptr_t mask, void *qobj) {
    (void)type; (void)handle; (void)mask;
    dispatch_source_s *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->base.kind = DOBJ_SOURCE;
    atomic_init(&s->base.rc, 1);
    dispatch_queue_s *q = qobj ? (dispatch_queue_s *)qobj : (dispatch_queue_s *)dispatch_get_global_queue(0, 0);
    s->target = q;
    atomic_fetch_add(&q->base.rc, 1);
    pthread_mutex_lock(&q->mu);
    q->timer = s;
    pthread_mutex_unlock(&q->mu);
    return s;
}

MT_EXPORT void dispatch_set_context(void *obj, void *ctx) {
    if (!obj) return;
    dispatch_obj *o = obj;
    if (o->kind == DOBJ_SOURCE) ((dispatch_source_s *)o)->ctx = ctx;
}

MT_EXPORT void dispatch_source_set_event_handler_f(void *obj, void (*fn)(void *)) {
    if (!obj) return;
    dispatch_source_s *s = obj;
    dispatch_queue_s *q = s->target;
    pthread_mutex_lock(&q->mu);
    s->handler = fn;
    pthread_mutex_unlock(&q->mu);
}

MT_EXPORT uint64_t dispatch_walltime(const struct timespec *when, int64_t delta) {
    struct timespec ts;
    if (when) ts = *when;
    else clock_gettime(CLOCK_REALTIME, &ts);
    int64_t ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec + delta;
    if (ns < 1) ns = 1;
    return (uint64_t)(-ns);
}

MT_EXPORT void dispatch_source_set_timer(void *obj, uint64_t start, uint64_t interval, uint64_t leeway) {
    (void)interval; (void)leeway;
    if (!obj) return;
    dispatch_source_s *s = obj;
    dispatch_queue_s *q = s->target;
    pthread_mutex_lock(&q->mu);
    if (start == UINT64_MAX) {
        s->armed = 0;
    } else if ((int64_t)start < 0) {
        int64_t ns = -(int64_t)start;
        s->deadline.tv_sec = (time_t)(ns / 1000000000LL);
        s->deadline.tv_nsec = (long)(ns % 1000000000LL);
        s->armed = 1;
    } else {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        s->deadline = now;
        s->armed = 1;
    }
    pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->mu);
}

MT_EXPORT void dispatch_resume(void *obj) {
    if (!obj) return;
    dispatch_obj *o = obj;
    if (o->kind == DOBJ_SOURCE) {
        dispatch_source_s *s = (dispatch_source_s *)o;
        dq_ensure_started(s->target);
        pthread_mutex_lock(&s->target->mu);
        s->resumed = 1;
        pthread_cond_signal(&s->target->cv);
        pthread_mutex_unlock(&s->target->mu);
    } else if (o->kind == DOBJ_QUEUE) {
        dq_ensure_started((dispatch_queue_s *)o);
    }
}

MT_EXPORT void dispatch_release(void *obj) {
    if (!obj) return;
    dispatch_obj *o = obj;
    if (o->kind == DOBJ_QUEUE) {
        dispatch_queue_s *q = (dispatch_queue_s *)o;
        if (q->immortal) return;
        if (atomic_fetch_sub(&o->rc, 1) > 1) return;
        pthread_mutex_lock(&q->mu);
        q->stopped = 1;
        int started = q->started;
        pthread_t tid = q->tid;
        pthread_cond_broadcast(&q->cv);
        pthread_mutex_unlock(&q->mu);
        if (started) {
            if (pthread_equal(pthread_self(), tid)) {
                pthread_detach(tid);
                return; /* worker frees q on exit */
            }
            pthread_join(tid, NULL);
        }
        pthread_cond_destroy(&q->cv);
        pthread_mutex_destroy(&q->mu);
        free(q);
    } else if (o->kind == DOBJ_SOURCE) {
        if (atomic_fetch_sub(&o->rc, 1) > 1) return;
        dispatch_source_s *s = (dispatch_source_s *)o;
        dispatch_queue_s *q = s->target;
        pthread_mutex_lock(&q->mu);
        if (q->timer == s) q->timer = NULL;
        s->armed = 0;
        pthread_cond_signal(&q->cv);
        pthread_mutex_unlock(&q->mu);
        free(s);
        dispatch_release(q);
    }
}

/* ============================================================================
 * 4. Minimal CoreFoundation
 * ========================================================================== */

MT_EXPORT void *__CFConstantStringClassReference[32];
MT_EXPORT const void *kCFAllocatorNull = (const void *)0x2;
MT_EXPORT const void *kCFTypeArrayCallBacks[5] = { 0 };
MT_EXPORT const void *kCFTypeDictionaryKeyCallBacks[6] = { 0 };
MT_EXPORT const void *kCFTypeDictionaryValueCallBacks[5] = { 0 };

typedef struct {
    void *isa;
    uintptr_t flags;
    const void *ptr;
    intptr_t len;
} AppleCFConstString;

static const AppleCFConstString kLocaleLangKeyStr = {
    (void *)&__CFConstantStringClassReference, 0x7c8, "kCFLocaleLanguageCodeKey", 24
};
static const AppleCFConstString kCocoaErrorDomainStr = {
    (void *)&__CFConstantStringClassReference, 0x7c8, "NSCocoaErrorDomain", 18
};
static const AppleCFConstString kLocFailReasonStr = {
    (void *)&__CFConstantStringClassReference, 0x7c8, "NSLocalizedFailureReason", 24
};
MT_EXPORT const void *NSLocaleLanguageCode = (const void *)&kLocaleLangKeyStr;
MT_EXPORT const void *kCFLocaleLanguageCode = (const void *)&kLocaleLangKeyStr;
MT_EXPORT const void *NSCocoaErrorDomain = (const void *)&kCocoaErrorDomainStr;
MT_EXPORT const void *NSLocalizedFailureReasonErrorKey = (const void *)&kLocFailReasonStr;

enum {
    CF_TYPE_STRING = 7,
    CF_TYPE_ARRAY = 19,
    CF_TYPE_DICT = 18,
    CF_TYPE_NUMBER = 22,
    CF_TYPE_BOOL = 21,
    CF_TYPE_DATA = 20,
    CF_TYPE_URL = 29,
    CF_TYPE_BUNDLE = 30,
    CF_TYPE_LOCALE = 31,
    CF_TYPE_READSTREAM = 32,
    CF_TYPE_ERROR = 33,
};

static int kShimCFIsaTag = 0x4346;

typedef struct {
    void *isa;
    uint32_t type;
    atomic_int rc;
} CFObj;

typedef struct {
    intptr_t location;
    intptr_t length;
} CFRange;

static int is_const_cfstr(const void *p) {
    if (!p) return 0;
    return *(void *const *)p == (void *)&__CFConstantStringClassReference;
}

typedef struct {
    CFObj hdr;
    uint16_t *u16;
    size_t len;
    size_t cap;
    char *utf8;
} CFStrObj;

typedef struct {
    CFObj hdr;
    const void **vals;
    size_t len;
    size_t cap;
    int retain_vals;
} CFArrObj;

typedef struct {
    CFObj hdr;
    const void **keys;
    const void **vals;
    size_t len;
    size_t cap;
    int retain_keys;
    int retain_vals;
} CFDictObj;

typedef struct {
    CFObj hdr;
    int64_t ival;
    double dval;
    int is_float;
} CFNumObj;

typedef struct {
    CFObj hdr;
    int bval;
} CFBoolObj;

typedef struct {
    CFObj hdr;
    uint8_t *bytes;
    size_t len;
    int owned;
} CFDataObj;

typedef struct {
    CFObj hdr;
    char *path;
} CFURLObj;

typedef struct {
    CFObj hdr;
    char *dir;
    CFStrObj *ident;
} CFBundleObj;

typedef struct {
    CFObj hdr;
    char *ident;
    CFStrObj *lang_str;
} CFLocaleObj;

typedef struct {
    CFObj hdr;
    char *path;
    uint8_t *buf;
    size_t len;
} CFReadStreamObj;

static CFBoolObj kCFBoolTrue  = { { &kShimCFIsaTag, CF_TYPE_BOOL, 0x3FFFFFFF }, 1 };
static CFBoolObj kCFBoolFalse = { { &kShimCFIsaTag, CF_TYPE_BOOL, 0x3FFFFFFF }, 0 };

static void *cf_alloc(size_t sz, uint32_t type) {
    CFObj *o = calloc(1, sz);
    if (!o) return NULL;
    o->isa = &kShimCFIsaTag;
    o->type = type;
    atomic_init(&o->rc, 1);
    return o;
}

MT_EXPORT uintptr_t CFGetTypeID(const void *cf) {
    if (!cf) return 0;
    if (is_const_cfstr(cf)) return CF_TYPE_STRING;
    return ((const CFObj *)cf)->type;
}

MT_EXPORT const void *CFRetain(const void *cf) {
    if (!cf || is_const_cfstr(cf)) return cf;
    CFObj *o = (CFObj *)cf;
    if (atomic_load(&o->rc) < 0x20000000) atomic_fetch_add(&o->rc, 1);
    return cf;
}

MT_EXPORT void CFRelease(const void *cf) {
    if (!cf || is_const_cfstr(cf)) return;
    CFObj *o = (CFObj *)cf;
    if (atomic_load(&o->rc) >= 0x20000000) return;
    if (atomic_fetch_sub(&o->rc, 1) > 1) return;
    switch (o->type) {
    case CF_TYPE_STRING: {
        CFStrObj *s = (CFStrObj *)o;
        free(s->u16);
        free(s->utf8);
        break;
    }
    case CF_TYPE_ARRAY: {
        CFArrObj *a = (CFArrObj *)o;
        if (a->retain_vals) {
            for (size_t i = 0; i < a->len; i++) CFRelease(a->vals[i]);
        }
        free(a->vals);
        break;
    }
    case CF_TYPE_DICT: {
        CFDictObj *d = (CFDictObj *)o;
        for (size_t i = 0; i < d->len; i++) {
            if (d->retain_keys) CFRelease(d->keys[i]);
            if (d->retain_vals) CFRelease(d->vals[i]);
        }
        free(d->keys);
        free(d->vals);
        break;
    }
    case CF_TYPE_DATA: {
        CFDataObj *d = (CFDataObj *)o;
        if (d->owned) free(d->bytes);
        break;
    }
    case CF_TYPE_URL:
        free(((CFURLObj *)o)->path);
        break;
    case CF_TYPE_BUNDLE: {
        CFBundleObj *b = (CFBundleObj *)o;
        free(b->dir);
        if (b->ident) CFRelease(b->ident);
        break;
    }
    case CF_TYPE_LOCALE: {
        CFLocaleObj *l = (CFLocaleObj *)o;
        free(l->ident);
        if (l->lang_str) CFRelease(l->lang_str);
        break;
    }
    case CF_TYPE_READSTREAM: {
        CFReadStreamObj *r = (CFReadStreamObj *)o;
        free(r->path);
        free(r->buf);
        break;
    }
    default:
        break;
    }
    free(o);
}

/* ---- CFString ---- */

static size_t utf8_to_utf16(const char *s, size_t nbytes, uint16_t **out_u16) {
    uint16_t *buf = malloc((nbytes + 2) * sizeof(uint16_t));
    if (!buf) { *out_u16 = NULL; return 0; }
    size_t n = 0;
    const uint8_t *p = (const uint8_t *)s;
    const uint8_t *end = p + nbytes;
    while (p < end) {
        uint32_t cp;
        if (*p < 0x80) { cp = *p++; }
        else if ((*p & 0xE0) == 0xC0 && p + 1 < end) {
            cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); p += 2;
        } else if ((*p & 0xF0) == 0xE0 && p + 2 < end) {
            cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3;
        } else if ((*p & 0xF8) == 0xF0 && p + 3 < end) {
            cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                 ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F); p += 4;
        } else { cp = *p++; }
        if (cp <= 0xFFFF) {
            buf[n++] = (uint16_t)cp;
        } else {
            cp -= 0x10000;
            buf[n++] = (uint16_t)(0xD800 + (cp >> 10));
            buf[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        }
    }
    buf[n] = 0;
    *out_u16 = buf;
    return n;
}

static size_t utf16_to_utf8(const uint16_t *u, size_t n, char *out, size_t maxb) {
    size_t pos = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = u[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            cp = 0x10000 + (((cp - 0xD800) << 10) | (u[++i] - 0xDC00));
        }
        if (cp < 0x80) {
            if (pos + 1 >= maxb) return (size_t)-1;
            out[pos++] = (char)cp;
        } else if (cp < 0x800) {
            if (pos + 2 >= maxb) return (size_t)-1;
            out[pos++] = (char)(0xC0 | (cp >> 6));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            if (pos + 3 >= maxb) return (size_t)-1;
            out[pos++] = (char)(0xE0 | (cp >> 12));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        } else {
            if (pos + 4 >= maxb) return (size_t)-1;
            out[pos++] = (char)(0xF0 | (cp >> 18));
            out[pos++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[pos++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    if (pos < maxb) out[pos] = 0;
    return pos;
}

static CFStrObj *cfstr_new_u16(const uint16_t *chars, size_t len) {
    CFStrObj *s = cf_alloc(sizeof *s, CF_TYPE_STRING);
    if (!s) return NULL;
    s->cap = len + 1;
    s->u16 = malloc(s->cap * sizeof(uint16_t));
    if (!s->u16) { free(s); return NULL; }
    if (len && chars) memcpy(s->u16, chars, len * sizeof(uint16_t));
    s->u16[len] = 0;
    s->len = len;
    return s;
}

static CFStrObj *cfstr_new_bytes(const char *bytes, size_t nbytes, uint32_t enc) {
    if (enc == 0x08000100U || enc == 0x0600U) {
        uint16_t *u = NULL;
        size_t n = utf8_to_utf16(bytes, nbytes, &u);
        CFStrObj *s = cf_alloc(sizeof *s, CF_TYPE_STRING);
        if (!s) { free(u); return NULL; }
        s->u16 = u;
        s->len = n;
        s->cap = nbytes + 2;
        return s;
    }
    /* MacRoman / Latin1 / ASCII: 1 byte -> 1 code unit */
    CFStrObj *s = cf_alloc(sizeof *s, CF_TYPE_STRING);
    if (!s) return NULL;
    s->cap = nbytes + 1;
    s->u16 = malloc(s->cap * sizeof(uint16_t));
    if (!s->u16) { free(s); return NULL; }
    for (size_t i = 0; i < nbytes; i++) s->u16[i] = (uint8_t)bytes[i];
    s->u16[nbytes] = 0;
    s->len = nbytes;
    return s;
}

MT_EXPORT intptr_t CFStringGetLength(const void *str) {
    if (!str) return 0;
    if (is_const_cfstr(str)) return ((const AppleCFConstString *)str)->len;
    return (intptr_t)((const CFStrObj *)str)->len;
}

MT_EXPORT uint16_t CFStringGetCharacterAtIndex(const void *str, intptr_t idx) {
    if (!str || idx < 0) return 0;
    if (is_const_cfstr(str)) {
        const AppleCFConstString *c = str;
        if (idx >= c->len) return 0;
        if (c->flags & 0x10) return ((const uint16_t *)c->ptr)[idx];
        return ((const uint8_t *)c->ptr)[idx];
    }
    const CFStrObj *s = str;
    if ((size_t)idx >= s->len) return 0;
    return s->u16[idx];
}

MT_EXPORT void CFStringGetCharacters(const void *str, CFRange range, uint16_t *buf) {
    if (!str || !buf || range.length <= 0) return;
    intptr_t slen = CFStringGetLength(str);
    for (intptr_t i = 0; i < range.length; i++) {
        intptr_t idx = range.location + i;
        buf[i] = (idx >= 0 && idx < slen) ? CFStringGetCharacterAtIndex(str, idx) : 0;
    }
}

MT_EXPORT const uint16_t *CFStringGetCharactersPtr(const void *str) {
    if (!str) return NULL;
    if (is_const_cfstr(str)) {
        const AppleCFConstString *c = str;
        return (c->flags & 0x10) ? (const uint16_t *)c->ptr : NULL;
    }
    return ((const CFStrObj *)str)->u16;
}

MT_EXPORT int CFStringGetCString(const void *str, char *buf, intptr_t bufSize, uint32_t enc) {
    if (!str || !buf || bufSize <= 0) return 0;
    intptr_t len = CFStringGetLength(str);
    if (is_const_cfstr(str)) {
        const AppleCFConstString *c = str;
        if (!(c->flags & 0x10)) {
            if (len + 1 > bufSize) return 0;
            memcpy(buf, c->ptr, (size_t)len);
            buf[len] = 0;
            return 1;
        }
    }
    const uint16_t *u16 = CFStringGetCharactersPtr(str);
    uint16_t *tmp = NULL;
    if (!u16) {
        tmp = malloc(((size_t)len + 1) * sizeof(uint16_t));
        if (!tmp) return 0;
        CFStringGetCharacters(str, (CFRange){ 0, len }, tmp);
        u16 = tmp;
    }
    int ok = 1;
    if (enc == 0x08000100U) {
        if (utf16_to_utf8(u16, (size_t)len, buf, (size_t)bufSize) == (size_t)-1) ok = 0;
    } else {
        if (len + 1 > bufSize) { ok = 0; }
        else {
            for (intptr_t i = 0; i < len; i++)
                buf[i] = u16[i] < 0x100 ? (char)u16[i] : '?';
            buf[len] = 0;
        }
    }
    free(tmp);
    return ok;
}

MT_EXPORT const char *CFStringGetCStringPtr(const void *str, uint32_t enc) {
    if (!str) return NULL;
    if (is_const_cfstr(str)) {
        const AppleCFConstString *c = str;
        return (c->flags & 0x10) ? NULL : (const char *)c->ptr;
    }
    CFStrObj *s = (CFStrObj *)str;
    if (!s->utf8) {
        size_t cap = s->len * 4 + 2;
        s->utf8 = malloc(cap);
        if (!s->utf8) return NULL;
        if (!CFStringGetCString(s, s->utf8, (intptr_t)cap, enc ? enc : 0x08000100U)) {
            free(s->utf8);
            s->utf8 = NULL;
            return NULL;
        }
    }
    return s->utf8;
}

MT_EXPORT intptr_t CFStringGetMaximumSizeForEncoding(intptr_t len, uint32_t enc) {
    (void)enc;
    return len * 4 + 1;
}

MT_EXPORT int CFStringGetFileSystemRepresentation(const void *str, char *buf, intptr_t maxSize) {
    return CFStringGetCString(str, buf, maxSize, 0x08000100U);
}

MT_EXPORT intptr_t CFStringGetMaximumSizeOfFileSystemRepresentation(const void *str) {
    return CFStringGetLength(str) * 4 + 1;
}

MT_EXPORT void *CFStringCreateWithCString(const void *alloc, const char *cstr, uint32_t enc) {
    (void)alloc;
    if (!cstr) return NULL;
    return cfstr_new_bytes(cstr, strlen(cstr), enc);
}

MT_EXPORT void *CFStringCreateWithCStringNoCopy(const void *alloc, const char *cstr, uint32_t enc,
                                                const void *dealloc) {
    (void)dealloc;
    return CFStringCreateWithCString(alloc, cstr, enc);
}

MT_EXPORT void *CFStringCreateWithCharactersNoCopy(const void *alloc, const uint16_t *chars,
                                                   intptr_t numChars, const void *dealloc) {
    (void)alloc; (void)dealloc;
    if (numChars < 0) numChars = 0;
    return cfstr_new_u16(chars, (size_t)numChars);
}

MT_EXPORT void *CFStringCreateWithPascalString(const void *alloc, const uint8_t *pstr, uint32_t enc) {
    (void)alloc;
    if (!pstr) return NULL;
    return cfstr_new_bytes((const char *)(pstr + 1), pstr[0], enc);
}

MT_EXPORT void *CFStringCreateCopy(const void *alloc, const void *str) {
    (void)alloc;
    if (!str) return NULL;
    intptr_t len = CFStringGetLength(str);
    CFStrObj *s = cfstr_new_u16(NULL, (size_t)len);
    if (!s) return NULL;
    CFStringGetCharacters(str, (CFRange){ 0, len }, s->u16);
    s->u16[len] = 0;
    return s;
}

MT_EXPORT void *CFStringCreateMutable(const void *alloc, intptr_t maxLen) {
    (void)alloc; (void)maxLen;
    return cfstr_new_u16(NULL, 0);
}

MT_EXPORT void *CFStringCreateMutableCopy(const void *alloc, intptr_t maxLen, const void *str) {
    (void)maxLen;
    return CFStringCreateCopy(alloc, str);
}

static void cfstr_ensure(CFStrObj *s, size_t need) {
    if (need + 1 <= s->cap) return;
    size_t ncap = s->cap ? s->cap * 2 : 32;
    while (ncap < need + 1) ncap *= 2;
    uint16_t *p = realloc(s->u16, ncap * sizeof(uint16_t));
    if (!p) return;
    s->u16 = p;
    s->cap = ncap;
}

MT_EXPORT void CFStringAppendCharacters(void *str, const uint16_t *chars, intptr_t numChars) {
    if (!str || !chars || numChars <= 0 || is_const_cfstr(str)) return;
    CFStrObj *s = str;
    cfstr_ensure(s, s->len + (size_t)numChars);
    memcpy(s->u16 + s->len, chars, (size_t)numChars * sizeof(uint16_t));
    s->len += (size_t)numChars;
    s->u16[s->len] = 0;
    free(s->utf8); s->utf8 = NULL;
}

MT_EXPORT void CFStringAppend(void *str, const void *appended) {
    if (!str || !appended || is_const_cfstr(str)) return;
    intptr_t n = CFStringGetLength(appended);
    if (n <= 0) return;
    CFStrObj *s = str;
    cfstr_ensure(s, s->len + (size_t)n);
    CFStringGetCharacters(appended, (CFRange){ 0, n }, s->u16 + s->len);
    s->len += (size_t)n;
    s->u16[s->len] = 0;
    free(s->utf8); s->utf8 = NULL;
}

MT_EXPORT void CFStringReplace(void *str, CFRange range, const void *repl) {
    if (!str || is_const_cfstr(str)) return;
    CFStrObj *s = str;
    size_t loc = range.location < 0 ? 0 : (size_t)range.location;
    if (loc > s->len) loc = s->len;
    size_t rlen = range.length < 0 ? 0 : (size_t)range.length;
    if (loc + rlen > s->len) rlen = s->len - loc;
    size_t nlen = repl ? (size_t)CFStringGetLength(repl) : 0;
    size_t new_total = s->len - rlen + nlen;
    cfstr_ensure(s, new_total);
    memmove(s->u16 + loc + nlen, s->u16 + loc + rlen, (s->len - loc - rlen) * sizeof(uint16_t));
    if (nlen && repl) CFStringGetCharacters(repl, (CFRange){ 0, (intptr_t)nlen }, s->u16 + loc);
    s->len = new_total;
    s->u16[s->len] = 0;
    free(s->utf8); s->utf8 = NULL;
}

MT_EXPORT void CFStringInsert(void *str, intptr_t idx, const void *inserted) {
    CFStringReplace(str, (CFRange){ idx, 0 }, inserted);
}

MT_EXPORT intptr_t CFStringCompare(const void *s1, const void *s2, uintptr_t opts) {
    if (s1 == s2) return 0;
    if (!s1) return -1;
    if (!s2) return 1;
    intptr_t l1 = CFStringGetLength(s1);
    intptr_t l2 = CFStringGetLength(s2);
    intptr_t m = l1 < l2 ? l1 : l2;
    int ci = (opts & 1) != 0;
    for (intptr_t i = 0; i < m; i++) {
        uint16_t c1 = CFStringGetCharacterAtIndex(s1, i);
        uint16_t c2 = CFStringGetCharacterAtIndex(s2, i);
        if (ci) {
            if (c1 < 128) c1 = (uint16_t)tolower(c1);
            if (c2 < 128) c2 = (uint16_t)tolower(c2);
        }
        if (c1 != c2) return c1 < c2 ? -1 : 1;
    }
    return l1 < l2 ? -1 : (l1 > l2 ? 1 : 0);
}

MT_EXPORT void *CFDataCreate(const void *alloc, const uint8_t *bytes, intptr_t len);

MT_EXPORT void *CFStringCreateExternalRepresentation(const void *alloc, const void *str,
                                                     uint32_t enc, uint8_t lossByte) {
    (void)lossByte;
    if (!str) return NULL;
    intptr_t len = CFStringGetLength(str);
    size_t cap = (size_t)len * 4 + 4;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    if (!CFStringGetCString(str, buf, (intptr_t)cap, enc)) {
        free(buf);
        return NULL;
    }
    void *data = CFDataCreate(alloc, (const uint8_t *)buf, (intptr_t)strlen(buf));
    free(buf);
    return data;
}

/* Apple ARM64 variadic ABI passes all variadic args on the stack at [sp]. */
static __attribute__((used)) void *cfstring_format_impl(const void *alloc, const void *opts, const void *fmt,
                                  const uintptr_t *apple_va) {
    (void)alloc; (void)opts;
    if (!fmt) return NULL;
    CFStrObj *out = CFStringCreateMutable(NULL, 0);
    if (!out) return NULL;
    intptr_t flen = CFStringGetLength(fmt);
    size_t ai = 0;
    for (intptr_t i = 0; i < flen; i++) {
        uint16_t c = CFStringGetCharacterAtIndex(fmt, i);
        if (c != '%' || i + 1 >= flen) {
            CFStringAppendCharacters(out, &c, 1);
            continue;
        }
        i++;
        /* Skip optional flags/length modifiers */
        int is_long = 0;
        while (i < flen) {
            uint16_t f = CFStringGetCharacterAtIndex(fmt, i);
            if (f == 'l' || f == 'z') { is_long++; i++; }
            else if (f == '-' || f == '+' || f == ' ' || f == '0' || (f >= '1' && f <= '9') || f == '.') { i++; }
            else break;
        }
        if (i >= flen) break;
        uint16_t spec = CFStringGetCharacterAtIndex(fmt, i);
        if (spec == '%') {
            CFStringAppendCharacters(out, &spec, 1);
        } else if (spec == '@') {
            const void *obj = (const void *)apple_va[ai++];
            if (obj) CFStringAppend(out, obj);
        } else if (spec == 's') {
            const char *cs = (const char *)apple_va[ai++];
            if (cs) {
                void *tmp = CFStringCreateWithCString(NULL, cs, 0x08000100U);
                CFStringAppend(out, tmp);
                CFRelease(tmp);
            }
        } else if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X') {
            uintptr_t v = apple_va[ai++];
            char num[64];
            if (spec == 'd' || spec == 'i')
                snprintf(num, sizeof num, "%lld", is_long ? (long long)(intptr_t)v : (long long)(int32_t)v);
            else if (spec == 'u')
                snprintf(num, sizeof num, "%llu", is_long ? (unsigned long long)v : (unsigned long long)(uint32_t)v);
            else
                snprintf(num, sizeof num, spec == 'X' ? "%llX" : "%llx",
                         is_long ? (unsigned long long)v : (unsigned long long)(uint32_t)v);
            void *tmp = CFStringCreateWithCString(NULL, num, 0x08000100U);
            CFStringAppend(out, tmp);
            CFRelease(tmp);
        } else if (spec == 'c') {
            uint16_t ch = (uint16_t)(apple_va[ai++] & 0xFF);
            CFStringAppendCharacters(out, &ch, 1);
        }
    }
    return out;
}

#ifdef __aarch64__
__asm__(
    ".text\n"
    ".globl CFStringCreateWithFormat\n"
    ".type CFStringCreateWithFormat, %function\n"
    "CFStringCreateWithFormat:\n"
    "  mov x3, sp\n"
    "  b cfstring_format_impl\n"
);
#else
MT_EXPORT void *CFStringCreateWithFormat(const void *alloc, const void *opts, const void *fmt, ...) {
    (void)alloc; (void)opts;
    return CFStringCreateCopy(NULL, fmt);
}
#endif

/* ---- CFBoolean / CFNumber / CFData ---- */

MT_EXPORT uintptr_t CFBooleanGetTypeID(void) { return CF_TYPE_BOOL; }
MT_EXPORT int CFBooleanGetValue(const void *b) {
    if (!b || CFGetTypeID(b) != CF_TYPE_BOOL) return 0;
    return ((const CFBoolObj *)b)->bval;
}

MT_EXPORT uintptr_t CFNumberGetTypeID(void) { return CF_TYPE_NUMBER; }

MT_EXPORT void *CFNumberCreate(const void *alloc, intptr_t type, const void *valPtr) {
    (void)alloc;
    if (!valPtr) return NULL;
    CFNumObj *n = cf_alloc(sizeof *n, CF_TYPE_NUMBER);
    if (!n) return NULL;
    switch (type) {
    case 1: case 7:  n->ival = *(const int8_t *)valPtr;  n->dval = (double)n->ival; break;
    case 2: case 8:  n->ival = *(const int16_t *)valPtr; n->dval = (double)n->ival; break;
    case 3: case 9:  n->ival = *(const int32_t *)valPtr; n->dval = (double)n->ival; break;
    case 4: case 10: case 11: case 14: case 15:
        n->ival = *(const int64_t *)valPtr; n->dval = (double)n->ival; break;
    case 5: case 12:
        n->dval = *(const float *)valPtr; n->ival = (int64_t)n->dval; n->is_float = 1; break;
    case 6: case 13: case 16:
        n->dval = *(const double *)valPtr; n->ival = (int64_t)n->dval; n->is_float = 1; break;
    default:
        n->ival = *(const int64_t *)valPtr; n->dval = (double)n->ival; break;
    }
    return n;
}

MT_EXPORT int CFNumberGetValue(const void *num, intptr_t type, void *valPtr) {
    if (!num || !valPtr || CFGetTypeID(num) != CF_TYPE_NUMBER) return 0;
    const CFNumObj *n = num;
    switch (type) {
    case 1: case 7:  *(int8_t *)valPtr  = (int8_t)n->ival; break;
    case 2: case 8:  *(int16_t *)valPtr = (int16_t)n->ival; break;
    case 3: case 9:  *(int32_t *)valPtr = (int32_t)n->ival; break;
    case 4: case 10: case 11: case 14: case 15:
        *(int64_t *)valPtr = n->ival; break;
    case 5: case 12:
        *(float *)valPtr = (float)n->dval; break;
    case 6: case 13: case 16:
        *(double *)valPtr = n->dval; break;
    default:
        *(int64_t *)valPtr = n->ival; break;
    }
    return 1;
}

MT_EXPORT void *CFDataCreate(const void *alloc, const uint8_t *bytes, intptr_t len) {
    (void)alloc;
    if (len < 0) len = 0;
    CFDataObj *d = cf_alloc(sizeof *d, CF_TYPE_DATA);
    if (!d) return NULL;
    d->bytes = malloc((size_t)len + 1);
    if (!d->bytes) { free(d); return NULL; }
    if (len && bytes) memcpy(d->bytes, bytes, (size_t)len);
    d->bytes[len] = 0;
    d->len = (size_t)len;
    d->owned = 1;
    return d;
}

MT_EXPORT void *CFDataCreateWithBytesNoCopy(const void *alloc, const uint8_t *bytes,
                                            intptr_t len, const void *dealloc) {
    (void)alloc; (void)dealloc;
    if (len < 0) len = 0;
    CFDataObj *d = cf_alloc(sizeof *d, CF_TYPE_DATA);
    if (!d) return NULL;
    d->bytes = (uint8_t *)bytes;
    d->len = (size_t)len;
    d->owned = 0;
    return d;
}

MT_EXPORT const uint8_t *CFDataGetBytePtr(const void *data) {
    if (!data || CFGetTypeID(data) != CF_TYPE_DATA) return NULL;
    return ((const CFDataObj *)data)->bytes;
}

MT_EXPORT intptr_t CFDataGetLength(const void *data) {
    if (!data || CFGetTypeID(data) != CF_TYPE_DATA) return 0;
    return (intptr_t)((const CFDataObj *)data)->len;
}

/* ---- CFArray ---- */

MT_EXPORT void *CFArrayCreateMutable(const void *alloc, intptr_t cap, const void *cbs) {
    (void)alloc;
    CFArrObj *a = cf_alloc(sizeof *a, CF_TYPE_ARRAY);
    if (!a) return NULL;
    a->retain_vals = (cbs != NULL);
    if (cap > 0) {
        a->vals = malloc((size_t)cap * sizeof(void *));
        if (a->vals) a->cap = (size_t)cap;
    }
    return a;
}

MT_EXPORT void CFArrayAppendValue(void *arr, const void *val) {
    if (!arr || CFGetTypeID(arr) != CF_TYPE_ARRAY) return;
    CFArrObj *a = arr;
    if (a->len == a->cap) {
        size_t ncap = a->cap ? a->cap * 2 : 8;
        const void **p = realloc(a->vals, ncap * sizeof(void *));
        if (!p) return;
        a->vals = p;
        a->cap = ncap;
    }
    a->vals[a->len++] = a->retain_vals ? CFRetain(val) : val;
}

MT_EXPORT void *CFArrayCreate(const void *alloc, const void **vals, intptr_t count, const void *cbs) {
    CFArrObj *a = CFArrayCreateMutable(alloc, count > 0 ? count : 0, cbs);
    if (!a) return NULL;
    for (intptr_t i = 0; i < count; i++) CFArrayAppendValue(a, vals[i]);
    return a;
}

MT_EXPORT intptr_t CFArrayGetCount(const void *arr) {
    if (!arr || CFGetTypeID(arr) != CF_TYPE_ARRAY) return 0;
    return (intptr_t)((const CFArrObj *)arr)->len;
}

MT_EXPORT const void *CFArrayGetValueAtIndex(const void *arr, intptr_t idx) {
    if (!arr || CFGetTypeID(arr) != CF_TYPE_ARRAY) return NULL;
    const CFArrObj *a = arr;
    if (idx < 0 || (size_t)idx >= a->len) return NULL;
    return a->vals[idx];
}

/* ---- CFDictionary ---- */

MT_EXPORT uintptr_t CFDictionaryGetTypeID(void) { return CF_TYPE_DICT; }

static int cf_key_equal(const void *a, const void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (CFGetTypeID(a) == CF_TYPE_STRING && CFGetTypeID(b) == CF_TYPE_STRING)
        return CFStringCompare(a, b, 0) == 0;
    return 0;
}

static CFDictObj *cfdict_new(size_t cap, int rk, int rv) {
    CFDictObj *d = cf_alloc(sizeof *d, CF_TYPE_DICT);
    if (!d) return NULL;
    d->retain_keys = rk;
    d->retain_vals = rv;
    if (cap > 0) {
        d->keys = malloc(cap * sizeof(void *));
        d->vals = malloc(cap * sizeof(void *));
        d->cap = cap;
    }
    return d;
}

static void cfdict_put(CFDictObj *d, const void *k, const void *v) {
    for (size_t i = 0; i < d->len; i++) {
        if (cf_key_equal(d->keys[i], k)) {
            if (d->retain_vals) { CFRetain(v); CFRelease(d->vals[i]); }
            d->vals[i] = v;
            return;
        }
    }
    if (d->len == d->cap) {
        size_t ncap = d->cap ? d->cap * 2 : 8;
        d->keys = realloc(d->keys, ncap * sizeof(void *));
        d->vals = realloc(d->vals, ncap * sizeof(void *));
        d->cap = ncap;
    }
    d->keys[d->len] = d->retain_keys ? CFRetain(k) : k;
    d->vals[d->len] = d->retain_vals ? CFRetain(v) : v;
    d->len++;
}

MT_EXPORT void *CFDictionaryCreate(const void *alloc, const void **keys, const void **vals,
                                   intptr_t count, const void *kcbs, const void *vcbs) {
    (void)alloc;
    if (count < 0) count = 0;
    CFDictObj *d = cfdict_new((size_t)count, kcbs != NULL, vcbs != NULL);
    if (!d) return NULL;
    for (intptr_t i = 0; i < count; i++) cfdict_put(d, keys[i], vals[i]);
    return d;
}

MT_EXPORT void *CFDictionaryCreateCopy(const void *alloc, const void *dict) {
    (void)alloc;
    if (!dict || CFGetTypeID(dict) != CF_TYPE_DICT) return NULL;
    const CFDictObj *s = dict;
    return CFDictionaryCreate(NULL, s->keys, s->vals, (intptr_t)s->len,
                              s->retain_keys ? &kCFTypeDictionaryKeyCallBacks : NULL,
                              s->retain_vals ? &kCFTypeDictionaryValueCallBacks : NULL);
}

MT_EXPORT int CFDictionaryGetValueIfPresent(const void *dict, const void *key, const void **outVal) {
    if (!dict || CFGetTypeID(dict) != CF_TYPE_DICT) return 0;
    const CFDictObj *d = dict;
    for (size_t i = 0; i < d->len; i++) {
        if (cf_key_equal(d->keys[i], key)) {
            if (outVal) *outVal = d->vals[i];
            return 1;
        }
    }
    return 0;
}

MT_EXPORT const void *CFDictionaryGetValue(const void *dict, const void *key) {
    const void *v = NULL;
    return CFDictionaryGetValueIfPresent(dict, key, &v) ? v : NULL;
}

/* ---- CFURL / CFBundle / CFLocale ---- */

static CFURLObj *cfurl_new(const char *path) {
    CFURLObj *u = cf_alloc(sizeof *u, CF_TYPE_URL);
    if (!u) return NULL;
    u->path = strdup(path ? path : "");
    return u;
}

MT_EXPORT void *CFURLCopyFileSystemPath(const void *url, intptr_t style) {
    (void)style;
    if (!url || CFGetTypeID(url) != CF_TYPE_URL) return NULL;
    return CFStringCreateWithCString(NULL, ((const CFURLObj *)url)->path, 0x08000100U);
}

static char g_dict_dir[1024] = "";
static CFBundleObj *g_dict_bundle = NULL;
static pthread_mutex_t g_dict_lock = PTHREAD_MUTEX_INITIALIZER;

static CFBundleObj *cfbundle_new(const char *dir, const char *ident) {
    CFBundleObj *b = cf_alloc(sizeof *b, CF_TYPE_BUNDLE);
    if (!b) return NULL;
    b->dir = strdup(dir ? dir : "");
    b->ident = CFStringCreateWithCString(NULL, ident ? ident : "com.apple.speech.synthesis.voice", 0x08000100U);
    return b;
}

MT_EXPORT void *CFBundleCreate(const void *alloc, const void *url) {
    (void)alloc;
    if (!url || CFGetTypeID(url) != CF_TYPE_URL) return NULL;
    return cfbundle_new(((const CFURLObj *)url)->path, "com.apple.speech.synthesis.voice");
}

MT_EXPORT void *CFBundleGetBundleWithIdentifier(const void *ident) {
    if (!ident) return NULL;
    char buf[256];
    if (!CFStringGetCString(ident, buf, sizeof buf, 0x08000100U)) return NULL;
    if (strcmp(buf, "com.apple.speech.SpeechDictionary") == 0) {
        pthread_mutex_lock(&g_dict_lock);
        if (!g_dict_bundle && g_dict_dir[0]) {
            g_dict_bundle = cfbundle_new(g_dict_dir, "com.apple.speech.SpeechDictionary");
            if (g_dict_bundle) atomic_store(&g_dict_bundle->hdr.rc, 0x3FFFFFFF);
        }
        CFBundleObj *res = g_dict_bundle;
        pthread_mutex_unlock(&g_dict_lock);
        return res;
    }
    return NULL;
}

MT_EXPORT const void *CFBundleGetIdentifier(const void *bundle) {
    if (!bundle || CFGetTypeID(bundle) != CF_TYPE_BUNDLE) return NULL;
    return ((const CFBundleObj *)bundle)->ident;
}

MT_EXPORT void *CFBundleCopyResourceURL(const void *bundle, const void *resName,
                                        const void *resType, const void *subDir) {
    if (!bundle || !resName || CFGetTypeID(bundle) != CF_TYPE_BUNDLE) return NULL;
    const CFBundleObj *b = bundle;
    char name[256], type[64] = "", sub[256] = "";
    if (!CFStringGetCString(resName, name, sizeof name, 0x08000100U)) return NULL;
    if (resType) CFStringGetCString(resType, type, sizeof type, 0x08000100U);
    if (subDir) CFStringGetCString(subDir, sub, sizeof sub, 0x08000100U);

    char fname[384];
    if (type[0]) snprintf(fname, sizeof fname, "%s.%s", name, type);
    else snprintf(fname, sizeof fname, "%s", name);

    const char *prefixes[] = {
        "",
        "/Resources",
        "/Contents/Resources",
        "/Contents/VoiceBundle/Contents/Resources",
    };
    char cand[1536];
    struct stat st;
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        if (sub[0])
            snprintf(cand, sizeof cand, "%s%s/%s/%s", b->dir, prefixes[i], sub, fname);
        else
            snprintf(cand, sizeof cand, "%s%s/%s", b->dir, prefixes[i], fname);
        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode))
            return cfurl_new(cand);
    }
    return NULL;
}

MT_EXPORT void *CFLocaleCreate(const void *alloc, const void *ident) {
    (void)alloc;
    char buf[64] = "en-US";
    if (ident) CFStringGetCString(ident, buf, sizeof buf, 0x08000100U);
    CFLocaleObj *l = cf_alloc(sizeof *l, CF_TYPE_LOCALE);
    if (!l) return NULL;
    l->ident = strdup(buf);
    char lang[32];
    size_t i = 0;
    while (buf[i] && buf[i] != '-' && buf[i] != '_' && i < sizeof lang - 1) {
        lang[i] = buf[i];
        i++;
    }
    lang[i] = 0;
    l->lang_str = CFStringCreateWithCString(NULL, lang[0] ? lang : "en", 0x08000100U);
    return l;
}

MT_EXPORT const void *CFLocaleGetValue(const void *locale, const void *key) {
    (void)key;
    if (!locale || CFGetTypeID(locale) != CF_TYPE_LOCALE) return NULL;
    return ((const CFLocaleObj *)locale)->lang_str;
}

MT_EXPORT double CFAbsoluteTimeGetCurrent(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9 - 978307200.0;
}

MT_EXPORT const void *CFPreferencesCopyAppValue(const void *key, const void *appID) {
    (void)key; (void)appID;
    return NULL;
}

MT_EXPORT void *CFErrorCreateWithUserInfoKeysAndValues(const void *alloc, const void *domain,
                                                       intptr_t code, const void **keys,
                                                       const void **vals, intptr_t n) {
    (void)alloc; (void)domain; (void)code; (void)keys; (void)vals; (void)n;
    return cf_alloc(sizeof(CFObj), CF_TYPE_ERROR);
}

/* ---- CFReadStream + CFPropertyList (bplist00 + XML plist) ---- */

MT_EXPORT void *CFReadStreamCreateWithFile(const void *alloc, const void *url) {
    (void)alloc;
    if (!url || CFGetTypeID(url) != CF_TYPE_URL) return NULL;
    CFReadStreamObj *r = cf_alloc(sizeof *r, CF_TYPE_READSTREAM);
    if (!r) return NULL;
    r->path = strdup(((const CFURLObj *)url)->path);
    return r;
}

MT_EXPORT int CFReadStreamOpen(void *stream) {
    if (!stream || CFGetTypeID(stream) != CF_TYPE_READSTREAM) return 0;
    CFReadStreamObj *r = stream;
    FILE *f = fopen(r->path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return 0; }
    r->buf = malloc((size_t)sz + 1);
    if (!r->buf) { fclose(f); return 0; }
    size_t nr = fread(r->buf, 1, (size_t)sz, f);
    fclose(f);
    r->buf[nr] = 0;
    r->len = nr;
    return 1;
}

static uint64_t read_be_u(const uint8_t *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

typedef struct {
    const uint8_t *data;
    size_t len;
    uint8_t off_sz;
    uint8_t ref_sz;
    uint64_t num_objs;
    uint64_t off_tbl;
} bplist_ctx;

static const void *bplist_read_obj(const bplist_ctx *c, uint64_t idx, int depth);

static uint64_t bplist_read_len(const bplist_ctx *c, size_t *pos, uint8_t info) {
    if (info != 0x0F) return info;
    if (*pos >= c->len) return 0;
    uint8_t marker = c->data[(*pos)++];
    if ((marker & 0xF0) != 0x10) return 0;
    size_t n = 1ULL << (marker & 0x0F);
    if (*pos + n > c->len) return 0;
    uint64_t v = read_be_u(c->data + *pos, n);
    *pos += n;
    return v;
}

static const void *bplist_read_obj(const bplist_ctx *c, uint64_t idx, int depth) {
    if (depth > 32 || idx >= c->num_objs) return NULL;
    size_t tbl_off = (size_t)(c->off_tbl + idx * c->off_sz);
    if (tbl_off + c->off_sz > c->len) return NULL;
    size_t pos = (size_t)read_be_u(c->data + tbl_off, c->off_sz);
    if (pos >= c->len) return NULL;
    uint8_t m = c->data[pos++];
    uint8_t kind = m >> 4;
    uint8_t info = m & 0x0F;
    switch (kind) {
    case 0x0:
        if (info == 0x08) return &kCFBoolFalse;
        if (info == 0x09) return &kCFBoolTrue;
        return NULL;
    case 0x1: { /* int */
        size_t n = 1ULL << info;
        if (pos + n > c->len) return NULL;
        uint64_t u = read_be_u(c->data + pos, n);
        int64_t sv = (n == 16) ? (int64_t)read_be_u(c->data + pos + 8, 8) : (int64_t)u;
        return CFNumberCreate(NULL, 4, &sv);
    }
    case 0x2: { /* real */
        size_t n = 1ULL << info;
        if (pos + n > c->len) return NULL;
        if (n == 4) {
            uint32_t u = (uint32_t)read_be_u(c->data + pos, 4);
            float fv; memcpy(&fv, &u, 4);
            return CFNumberCreate(NULL, 5, &fv);
        } else if (n == 8) {
            uint64_t u = read_be_u(c->data + pos, 8);
            double dv; memcpy(&dv, &u, 8);
            return CFNumberCreate(NULL, 6, &dv);
        }
        return NULL;
    }
    case 0x4: { /* data */
        uint64_t n = bplist_read_len(c, &pos, info);
        if (pos + n > c->len) return NULL;
        return CFDataCreate(NULL, c->data + pos, (intptr_t)n);
    }
    case 0x5: { /* ASCII string */
        uint64_t n = bplist_read_len(c, &pos, info);
        if (pos + n > c->len) return NULL;
        return cfstr_new_bytes((const char *)(c->data + pos), (size_t)n, 0x0600U);
    }
    case 0x6: { /* UTF-16BE string */
        uint64_t n = bplist_read_len(c, &pos, info);
        if (pos + n * 2 > c->len) return NULL;
        uint16_t *u = malloc(((size_t)n + 1) * sizeof(uint16_t));
        if (!u) return NULL;
        for (uint64_t i = 0; i < n; i++)
            u[i] = (uint16_t)((c->data[pos + i * 2] << 8) | c->data[pos + i * 2 + 1]);
        u[n] = 0;
        CFStrObj *s = cfstr_new_u16(u, (size_t)n);
        free(u);
        return s;
    }
    case 0xA: { /* array */
        uint64_t n = bplist_read_len(c, &pos, info);
        if (pos + n * c->ref_sz > c->len) return NULL;
        CFArrObj *a = CFArrayCreateMutable(NULL, (intptr_t)n, &kCFTypeArrayCallBacks);
        for (uint64_t i = 0; i < n; i++) {
            uint64_t ref = read_be_u(c->data + pos + i * c->ref_sz, c->ref_sz);
            const void *el = bplist_read_obj(c, ref, depth + 1);
            if (el) { CFArrayAppendValue(a, el); CFRelease(el); }
        }
        return a;
    }
    case 0xD: { /* dict */
        uint64_t n = bplist_read_len(c, &pos, info);
        if (pos + n * 2 * c->ref_sz > c->len) return NULL;
        CFDictObj *d = cfdict_new((size_t)n, 1, 1);
        for (uint64_t i = 0; i < n; i++) {
            uint64_t kr = read_be_u(c->data + pos + i * c->ref_sz, c->ref_sz);
            uint64_t vr = read_be_u(c->data + pos + (n + i) * c->ref_sz, c->ref_sz);
            const void *k = bplist_read_obj(c, kr, depth + 1);
            const void *v = bplist_read_obj(c, vr, depth + 1);
            if (k && v) cfdict_put(d, k, v);
            if (k) CFRelease(k);
            if (v) CFRelease(v);
        }
        return d;
    }
    default:
        return NULL;
    }
}

static const void *parse_bplist(const uint8_t *data, size_t len) {
    if (len < 40 || memcmp(data, "bplist00", 8) != 0) return NULL;
    const uint8_t *tr = data + len - 32;
    bplist_ctx c;
    c.data = data;
    c.len = len - 32;
    c.off_sz = tr[6];
    c.ref_sz = tr[7];
    c.num_objs = read_be_u(tr + 8, 8);
    uint64_t top = read_be_u(tr + 16, 8);
    c.off_tbl = read_be_u(tr + 24, 8);
    if (c.off_sz == 0 || c.off_sz > 8 || c.ref_sz == 0 || c.ref_sz > 8) return NULL;
    if (c.off_tbl >= c.len) return NULL;
    return bplist_read_obj(&c, top, 0);
}

static void xml_skip_ws(const char **p) {
    while (**p && (isspace((unsigned char)**p))) (*p)++;
}

static const void *parse_xml_val(const char **p, int depth);

static char *xml_read_text(const char **p, const char *end_tag) {
    const char *e = strstr(*p, end_tag);
    if (!e) return NULL;
    size_t n = (size_t)(e - *p);
    char *s = malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, *p, n);
    s[n] = 0;
    *p = e + strlen(end_tag);
    return s;
}

static const void *parse_xml_val(const char **p, int depth) {
    if (depth > 32) return NULL;
    for (;;) {
        xml_skip_ws(p);
        if (strncmp(*p, "<!--", 4) == 0) {
            const char *e = strstr(*p, "-->");
            if (!e) return NULL;
            *p = e + 3;
            continue;
        }
        break;
    }
    if (strncmp(*p, "<dict>", 6) == 0) {
        *p += 6;
        CFDictObj *d = cfdict_new(8, 1, 1);
        for (;;) {
            xml_skip_ws(p);
            if (strncmp(*p, "</dict>", 7) == 0) { *p += 7; break; }
            if (strncmp(*p, "<key>", 5) != 0) break;
            *p += 5;
            char *ks = xml_read_text(p, "</key>");
            if (!ks) break;
            void *k = CFStringCreateWithCString(NULL, ks, 0x08000100U);
            free(ks);
            const void *v = parse_xml_val(p, depth + 1);
            if (k && v) cfdict_put(d, k, v);
            if (k) CFRelease(k);
            if (v) CFRelease(v);
        }
        return d;
    }
    if (strncmp(*p, "<dict/>", 7) == 0) { *p += 7; return cfdict_new(0, 1, 1); }
    if (strncmp(*p, "<array>", 7) == 0) {
        *p += 7;
        CFArrObj *a = CFArrayCreateMutable(NULL, 8, &kCFTypeArrayCallBacks);
        for (;;) {
            xml_skip_ws(p);
            if (strncmp(*p, "</array>", 8) == 0) { *p += 8; break; }
            const void *v = parse_xml_val(p, depth + 1);
            if (!v) break;
            CFArrayAppendValue(a, v);
            CFRelease(v);
        }
        return a;
    }
    if (strncmp(*p, "<array/>", 8) == 0) { *p += 8; return CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks); }
    if (strncmp(*p, "<string>", 8) == 0) {
        *p += 8;
        char *t = xml_read_text(p, "</string>");
        if (!t) return NULL;
        void *s = CFStringCreateWithCString(NULL, t, 0x08000100U);
        free(t);
        return s;
    }
    if (strncmp(*p, "<string/>", 9) == 0) { *p += 9; return CFStringCreateWithCString(NULL, "", 0x08000100U); }
    if (strncmp(*p, "<integer>", 9) == 0) {
        *p += 9;
        char *t = xml_read_text(p, "</integer>");
        if (!t) return NULL;
        int64_t v = strtoll(t, NULL, 10);
        free(t);
        return CFNumberCreate(NULL, 4, &v);
    }
    if (strncmp(*p, "<real>", 6) == 0) {
        *p += 6;
        char *t = xml_read_text(p, "</real>");
        if (!t) return NULL;
        double v = strtod(t, NULL);
        free(t);
        return CFNumberCreate(NULL, 6, &v);
    }
    if (strncmp(*p, "<true/>", 7) == 0) { *p += 7; return &kCFBoolTrue; }
    if (strncmp(*p, "<false/>", 8) == 0) { *p += 8; return &kCFBoolFalse; }
    return NULL;
}

MT_EXPORT const void *CFPropertyListCreateWithStream(const void *alloc, const void *stream,
                                                     intptr_t len, uintptr_t opts,
                                                     intptr_t *fmt, void **err) {
    (void)alloc; (void)len; (void)opts;
    if (err) *err = NULL;
    if (!stream || CFGetTypeID(stream) != CF_TYPE_READSTREAM) return NULL;
    const CFReadStreamObj *r = stream;
    if (!r->buf || !r->len) return NULL;
    if (r->len >= 8 && memcmp(r->buf, "bplist00", 8) == 0) {
        if (fmt) *fmt = 200;
        return parse_bplist(r->buf, r->len);
    }
    const char *p = strstr((const char *)r->buf, "<plist");
    if (p) {
        p = strchr(p, '>');
        if (p) {
            p++;
            if (fmt) *fmt = 100;
            return parse_xml_val(&p, 0);
        }
    }
    return NULL;
}

/* ============================================================================
 * 5. AudioToolbox: ExtAudioFile PCM sink + AudioConverter (FAAD2 AAC for Vicki/Alex)
 * ========================================================================== */

typedef struct {
    double mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
} AudioStreamBasicDescription;

typedef struct {
    uint32_t mNumberChannels;
    uint32_t mDataByteSize;
    void *mData;
} AudioBuffer;

typedef struct {
    uint32_t mNumberBuffers;
    AudioBuffer mBuffers[1];
} AudioBufferList;

typedef struct {
    int64_t mStartOffset;
    uint32_t mVariableFramesInPacket;
    uint32_t mDataByteSize;
} AudioStreamPacketDescription;

typedef struct {
    void (*on_pcm)(void *user, const int16_t *pcm, size_t nframes);
    void *user;
    int *out_sample_rate;
    AudioStreamBasicDescription fmt;
    int has_fmt;
    int16_t *scratch;
    size_t scratch_cap;
} mt_sink;

MT_EXPORT int32_t ExtAudioFileCreateWithURL(const void *url, uint32_t ftype,
                                            const void *asbd, const void *layout,
                                            uint32_t flags, void **out) {
    (void)url; (void)ftype; (void)asbd; (void)layout; (void)flags;
    if (out) *out = NULL;
    return -50;
}

MT_EXPORT int32_t ExtAudioFileDispose(void *eaf) { (void)eaf; return 0; }

MT_EXPORT int32_t ExtAudioFileGetProperty(void *eaf, uint32_t prop, uint32_t *ioSize, void *out) {
    if (!eaf || !out) return -50;
    if (prop == 0x6166696CU /* 'afil' */) {
        if (ioSize) *ioSize = sizeof(void *);
        *(void **)out = eaf;
        return 0;
    }
    if (prop == 0x61636E76U /* 'acnv' */) {
        if (ioSize) *ioSize = sizeof(void *);
        *(void **)out = NULL;
        return 0;
    }
    return -50;
}

MT_EXPORT int32_t ExtAudioFileSetProperty(void *eaf, uint32_t prop, uint32_t size, const void *data) {
    mt_sink *s = eaf;
    if (s && prop == 0x63666D74U /* 'cfmt' */ && size >= sizeof(AudioStreamBasicDescription) && data) {
        const AudioStreamBasicDescription *asbd = data;
        s->fmt = *asbd;
        s->has_fmt = 1;
        if (s->out_sample_rate && asbd->mSampleRate > 0)
            *s->out_sample_rate = (int)(asbd->mSampleRate + 0.5);
    }
    return 0;
}

MT_EXPORT int32_t ExtAudioFileWrite(void *eaf, uint32_t nFrames, const AudioBufferList *abl) {
    mt_sink *s = eaf;
    if (!s || !abl || abl->mNumberBuffers < 1 || !nFrames) return 0;
    if (!s->on_pcm) return 0;
    const void *raw = abl->mBuffers[0].mData;
    if (!raw) return 0;
    if (nFrames > s->scratch_cap) {
        int16_t *p = realloc(s->scratch, nFrames * sizeof(int16_t));
        if (!p) return -108;
        s->scratch = p;
        s->scratch_cap = nFrames;
    }
    uint32_t ch = (s->has_fmt && s->fmt.mChannelsPerFrame > 0) ? s->fmt.mChannelsPerFrame : 1;
    uint32_t bits = (s->has_fmt && s->fmt.mBitsPerChannel > 0) ? s->fmt.mBitsPerChannel : 32;
    uint32_t flags = s->has_fmt ? s->fmt.mFormatFlags : 0xC0CU;
    if ((flags & 1U) && bits == 32) {
        /* 32-bit float PCM */
        const float *fsrc = (const float *)raw;
        for (uint32_t i = 0; i < nFrames; i++) {
            float fv = fsrc[i * ch] * 32767.0f;
            if (fv > 32767.0f) fv = 32767.0f;
            else if (fv < -32768.0f) fv = -32768.0f;
            s->scratch[i] = (int16_t)fv;
        }
    } else if (bits == 16) {
        const int16_t *ssrc = (const int16_t *)raw;
        for (uint32_t i = 0; i < nFrames; i++) s->scratch[i] = ssrc[i * ch];
    } else {
        /* Canonical AudioUnit 8.24 fixed-point int32 (shift = frac_bits - 15; default 24 - 15 = 9). */
        uint32_t frac = (flags >> 7) & 0x3FU;
        int shift = frac >= 15 ? (int)(frac - 15) : 9;
        const int32_t *isrc = (const int32_t *)raw;
        for (uint32_t i = 0; i < nFrames; i++) {
            int32_t v = isrc[i * ch] >> shift;
            if (v > 32767) v = 32767;
            else if (v < -32768) v = -32768;
            s->scratch[i] = (int16_t)v;
        }
    }
    s->on_pcm(s->user, s->scratch, nFrames);
    return 0;
}

MT_EXPORT int32_t AudioFileOptimize(void *af) { (void)af; return 0; }
MT_EXPORT int32_t AudioFileSetProperty(void *af, uint32_t p, uint32_t sz, const void *d) {
    (void)af; (void)p; (void)sz; (void)d; return 0;
}

MT_EXPORT uint32_t AudioComponentCount(const void *desc) { (void)desc; return 1; }
MT_EXPORT void *AudioComponentFindNext(void *c, const void *d) { (void)c; (void)d; return NULL; }
MT_EXPORT int32_t AudioComponentInstanceNew(void *c, void **out) { (void)c; if (out) *out = NULL; return -1; }
MT_EXPORT int32_t AudioComponentInstanceDispose(void *c) { (void)c; return 0; }
MT_EXPORT void *AudioComponentRegister(const void *d, const void *n, uint32_t v, void *f) {
    (void)d; (void)n; (void)v; (void)f; return NULL;
}
MT_EXPORT int32_t AudioOutputUnitStart(void *u) { (void)u; return 0; }
MT_EXPORT int32_t AudioOutputUnitStop(void *u) { (void)u; return 0; }
MT_EXPORT int32_t AudioUnitSetProperty(void *u, uint32_t p, uint32_t s, uint32_t e, const void *d, uint32_t sz) {
    (void)u; (void)p; (void)s; (void)e; (void)d; (void)sz; return 0;
}
MT_EXPORT int32_t AudioUnitUninitialize(void *u) { (void)u; return 0; }

MT_EXPORT int32_t AudioFormatGetProperty(uint32_t prop, uint32_t inSize, const void *inSpec,
                                         uint32_t *ioOutSize, void *outData) {
    if (prop == 0x66657866U /* 'fexf': FormatIsExternallyFramed */) {
        if (outData && ioOutSize && *ioOutSize >= 4) {
            uint32_t is_ext = 0;
            if (inSpec && inSize >= sizeof(AudioStreamBasicDescription)) {
                const AudioStreamBasicDescription *a = inSpec;
                if (a->mFormatID == 0x61616320U /* 'aac ' */ ||
                    a->mFormatID == 0x6F707573U /* 'opus' */)
                    is_ext = 1;
            }
            *(uint32_t *)outData = is_ext;
            *ioOutSize = 4;
            return 0;
        }
    }
    if (prop == 0x666D7469U /* 'fmti': FormatInfo */) {
        if (outData && ioOutSize && *ioOutSize >= sizeof(AudioStreamBasicDescription)) {
            AudioStreamBasicDescription *a = outData;
            if (a->mFormatID == 0x61616320U /* 'aac ' */) {
                if (!a->mFramesPerPacket) a->mFramesPerPacket = 1024;
                if (!a->mChannelsPerFrame) a->mChannelsPerFrame = 1;
                if (a->mSampleRate <= 0.0) a->mSampleRate = 22050.0;
            }
            return 0;
        }
    }
    return 0;
}

typedef struct {
    AudioStreamBasicDescription in_fmt;
    AudioStreamBasicDescription out_fmt;
    uint8_t asc[16];
    size_t asc_len;
    uint32_t prime_method;
    uint32_t prime_leading;
    uint32_t prime_skip;
    int16_t pending[4096];
    uint32_t pending_pos;
    uint32_t pending_len;
#ifdef HAVE_FAAD2
    NeAACDecHandle faad;
    int faad_inited;
#endif
} mt_ac;

static int extract_asc_from_esds(const uint8_t *buf, size_t len, uint8_t *out, size_t *out_len) {
    /* Locate ISO 14496-1 DecoderSpecificInfo tag 0x05 inside raw esds or QuickTime frma/esds atom. */
    for (size_t i = 0; i + 4 < len; i++) {
        if (buf[i] == 0x05) {
            size_t p = i + 1;
            uint32_t sz = 0;
            int cnt = 0;
            while (p < len && cnt < 4) {
                uint8_t b = buf[p++];
                sz = (sz << 7) | (b & 0x7F);
                cnt++;
                if (!(b & 0x80)) break;
            }
            if (sz >= 2 && sz <= 16 && p + sz <= len) {
                /* Basic sanity: AAC-LC objectType = 2 (top 5 bits = 0x10..0x17) */
                if ((buf[p] >> 3) == 2 || (buf[p] >> 3) == 5) {
                    memcpy(out, buf + p, sz);
                    *out_len = sz;
                    return 1;
                }
            }
        }
    }
    return 0;
}

#ifdef HAVE_FAAD2
static int mt_ac_init_faad(mt_ac *c) {
    if (c->faad) { NeAACDecClose(c->faad); c->faad = NULL; }
    c->faad = NeAACDecOpen();
    if (!c->faad) return 0;
    NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(c->faad);
    cfg->outputFormat = FAAD_FMT_16BIT;
    cfg->downMatrix = 1;
    cfg->dontUpSampleImplicitSBR = 1;
    NeAACDecSetConfiguration(c->faad, cfg);
    uint8_t def_asc[2] = { 0x13, 0x88 }; /* AAC-LC, 22050 Hz, 1 ch */
    uint8_t *asc = c->asc_len >= 2 ? c->asc : def_asc;
    uint32_t asc_len = c->asc_len >= 2 ? (uint32_t)c->asc_len : 2;
    unsigned long sr = 22050;
    unsigned char ch = 1;
    if (NeAACDecInit2(c->faad, asc, asc_len, &sr, &ch) != 0) {
        NeAACDecClose(c->faad);
        c->faad = NULL;
        return 0;
    }
    /* FAAD2 drops the very first decoded packet when hDecoder->frame <= 1.
     * MEOWACDecoder sets kConverterPrimeMethod_None (2) and handles priming
     * offsets itself in MEOWACIterator, expecting Packet 0 to emit 1024 samples
     * immediately. Setting frame=1 makes Packet 0 increment to 2 and output. */
    NeAACDecPostSeekReset(c->faad, 1);
    c->faad_inited = 1;
    c->prime_skip = c->prime_leading;
    c->pending_pos = 0;
    c->pending_len = 0;
    return 1;
}
#endif

MT_EXPORT int32_t AudioConverterNew(const AudioStreamBasicDescription *inFmt,
                                    const AudioStreamBasicDescription *outFmt, void **out) {
    if (!inFmt || !outFmt || !out) return -50;
    mt_ac *c = calloc(1, sizeof *c);
    if (!c) return -108;
    c->in_fmt = *inFmt;
    c->out_fmt = *outFmt;
    c->prime_method = 2; /* kConverterPrimeMethod_None */
    *out = c;
    return 0;
}

MT_EXPORT int32_t AudioConverterDispose(void *conv) {
    mt_ac *c = conv;
    if (!c) return 0;
#ifdef HAVE_FAAD2
    if (c->faad) NeAACDecClose(c->faad);
#endif
    free(c);
    return 0;
}

MT_EXPORT int32_t AudioConverterReset(void *conv) {
    mt_ac *c = conv;
    if (!c) return 0;
    c->pending_pos = 0;
    c->pending_len = 0;
    c->prime_skip = c->prime_leading;
#ifdef HAVE_FAAD2
    /* Re-init FAAD2 for a completely clean zeroed IMDCT overlap buffer and frame=1. */
    if (c->faad_inited) mt_ac_init_faad(c);
#endif
    return 0;
}

MT_EXPORT int32_t AudioConverterSetProperty(void *conv, uint32_t prop, uint32_t size, const void *data) {
    mt_ac *c = conv;
    if (!c) return -50;
    if (prop == 0x646D6763U /* 'dmgc': magic cookie */ && data && size > 0) {
        extract_asc_from_esds((const uint8_t *)data, size, c->asc, &c->asc_len);
#ifdef HAVE_FAAD2
        mt_ac_init_faad(c);
#endif
    } else if (prop == 0x70726D6DU /* 'prmm': PrimeMethod */ && data && size >= 4) {
        c->prime_method = *(const uint32_t *)data;
    } else if (prop == 0x7072696DU /* 'prim': PrimeInfo */ && data && size >= 4) {
        c->prime_leading = *(const uint32_t *)data;
        c->prime_skip = c->prime_leading;
    }
    return 0;
}

typedef int32_t (*ac_data_proc)(void *conv, uint32_t *ioNumPkts, AudioBufferList *ioData,
                                AudioStreamPacketDescription **outPktDesc, void *user);

static uint32_t mt_ac_write_out(const mt_ac *c, void *dst_raw, uint32_t dst_off,
                                const int16_t *src, uint32_t n) {
    uint32_t bits = c->out_fmt.mBitsPerChannel ? c->out_fmt.mBitsPerChannel : 16;
    uint32_t flags = c->out_fmt.mFormatFlags;
    if ((flags & 1U) && bits == 32) {
        float *dst = (float *)dst_raw + dst_off;
        for (uint32_t i = 0; i < n; i++) dst[i] = (float)src[i] / 32768.0f;
    } else if (bits == 32) {
        int32_t *dst = (int32_t *)dst_raw + dst_off;
        for (uint32_t i = 0; i < n; i++) dst[i] = ((int32_t)src[i]) << 16;
    } else {
        int16_t *dst = (int16_t *)dst_raw + dst_off;
        memcpy(dst, src, n * sizeof(int16_t));
    }
    return n;
}

MT_EXPORT int32_t AudioConverterFillComplexBuffer(void *conv, ac_data_proc proc, void *user,
                                                  uint32_t *ioOutPktSize, AudioBufferList *outData,
                                                  AudioStreamPacketDescription *outDesc) {
    (void)outDesc;
    mt_ac *c = conv;
    if (!c || !proc || !ioOutPktSize || !outData || outData->mNumberBuffers < 1) return -50;
    uint32_t want = *ioOutPktSize;
    void *dst_raw = outData->mBuffers[0].mData;
    uint32_t frame_bytes = c->out_fmt.mBytesPerFrame ? c->out_fmt.mBytesPerFrame : sizeof(int16_t);
    uint32_t produced = 0;

    if (c->pending_pos < c->pending_len) {
        uint32_t avail = c->pending_len - c->pending_pos;
        uint32_t take = avail < want ? avail : want;
        mt_ac_write_out(c, dst_raw, produced, c->pending + c->pending_pos, take);
        c->pending_pos += take;
        produced += take;
        if (c->pending_pos == c->pending_len) c->pending_pos = c->pending_len = 0;
    }

#ifdef HAVE_FAAD2
    if (!c->faad_inited) mt_ac_init_faad(c);
    while (produced < want && c->faad) {
        AudioBufferList in_abl;
        memset(&in_abl, 0, sizeof in_abl);
        in_abl.mNumberBuffers = 1;
        uint32_t npkts = 1;
        AudioStreamPacketDescription *pdesc = NULL;
        int32_t st = proc(conv, &npkts, &in_abl, &pdesc, user);
        if (st != 0 || npkts == 0 || !in_abl.mBuffers[0].mData || !in_abl.mBuffers[0].mDataByteSize)
            break;
        const uint8_t *base = (const uint8_t *)in_abl.mBuffers[0].mData;
        for (uint32_t p = 0; p < npkts; p++) {
            const uint8_t *pkt = base;
            uint32_t pkt_len = in_abl.mBuffers[0].mDataByteSize;
            if (pdesc) {
                pkt = base + pdesc[p].mStartOffset;
                pkt_len = pdesc[p].mDataByteSize;
            }
            if (!pkt_len) continue;
            NeAACDecFrameInfo fi;
            memset(&fi, 0, sizeof fi);
            int16_t *pcm = (int16_t *)NeAACDecDecode(c->faad, &fi, (unsigned char *)pkt, pkt_len);
            if (fi.error || !pcm || fi.samples == 0) continue;
            uint32_t nsamp = (uint32_t)fi.samples;
            uint32_t ch = fi.channels > 0 ? fi.channels : 1;
            if (ch > 1) nsamp /= ch;
            int16_t mono_tmp[4096];
            const int16_t *src = pcm;
            if (ch > 1) {
                if (nsamp > 4096) nsamp = 4096;
                for (uint32_t i = 0; i < nsamp; i++) mono_tmp[i] = pcm[i * ch];
                src = mono_tmp;
            }
            if (c->prime_skip > 0) {
                uint32_t drop = nsamp < c->prime_skip ? nsamp : c->prime_skip;
                c->prime_skip -= drop;
                src += drop;
                nsamp -= drop;
                if (nsamp == 0) continue;
            }
            uint32_t need = want - produced;
            uint32_t take = nsamp < need ? nsamp : need;
            if (take > 0) {
                mt_ac_write_out(c, dst_raw, produced, src, take);
                produced += take;
            }
            if (take < nsamp) {
                uint32_t rem = nsamp - take;
                if (rem > 4096) rem = 4096;
                memcpy(c->pending, src + take, rem * sizeof(int16_t));
                c->pending_pos = 0;
                c->pending_len = rem;
            }
        }
    }
#else
    (void)dst_raw; (void)want; (void)user;
#endif
    *ioOutPktSize = produced;
    outData->mBuffers[0].mDataByteSize = produced * frame_bytes;
    return 0;
}

/* ============================================================================
 * 6. Accelerate: cblas + vDSP (including Apple split-complex radix-2 real FFT)
 * ========================================================================== */

typedef struct { float *realp; float *imagp; } DSPSplitComplex;
typedef struct { float real; float imag; } DSPComplex;

MT_EXPORT void catlas_sset(int N, float alpha, float *X, int incX) {
    for (int i = 0; i < N; i++) X[i * incX] = alpha;
}

MT_EXPORT int cblas_isamax(int N, const float *X, int incX) {
    if (N <= 0) return 0;
    int best = 0;
    float bestv = fabsf(X[0]);
    for (int i = 1; i < N; i++) {
        float v = fabsf(X[i * incX]);
        if (v > bestv) { bestv = v; best = i; }
    }
    return best;
}

MT_EXPORT void cblas_saxpy(int N, float alpha, const float *X, int incX, float *Y, int incY) {
    for (int i = 0; i < N; i++) Y[i * incY] += alpha * X[i * incX];
}

MT_EXPORT void cblas_scopy(int N, const float *X, int incX, float *Y, int incY) {
    for (int i = 0; i < N; i++) Y[i * incY] = X[i * incX];
}

MT_EXPORT float cblas_sdot(int N, const float *X, int incX, const float *Y, int incY) {
    double s = 0.0;
    for (int i = 0; i < N; i++) s += (double)X[i * incX] * (double)Y[i * incY];
    return (float)s;
}

MT_EXPORT void cblas_sscal(int N, float alpha, float *X, int incX) {
    for (int i = 0; i < N; i++) X[i * incX] *= alpha;
}

/* CBLAS enum: RowMajor=101, ColMajor=102; NoTrans=111, Trans=112, ConjTrans=113 */
MT_EXPORT void cblas_sgemv(int order, int trans, int M, int N, float alpha,
                           const float *A, int lda, const float *X, int incX,
                           float beta, float *Y, int incY) {
    int rows = (trans == 111) ? M : N;
    int cols = (trans == 111) ? N : M;
    for (int i = 0; i < rows; i++) {
        double sum = 0.0;
        for (int j = 0; j < cols; j++) {
            float a;
            if (order == 101)
                a = (trans == 111) ? A[i * lda + j] : A[j * lda + i];
            else
                a = (trans == 111) ? A[j * lda + i] : A[i * lda + j];
            sum += (double)a * (double)X[j * incX];
        }
        Y[i * incY] = (beta == 0.0f ? 0.0f : beta * Y[i * incY]) + alpha * (float)sum;
    }
}

MT_EXPORT void cblas_sgemm(int order, int transA, int transB, int M, int N, int K,
                           float alpha, const float *A, int lda, const float *B, int ldb,
                           float beta, float *C, int ldc) {
    for (int i = 0; i < M; i++) {
        for (int j = 0; j < N; j++) {
            double sum = 0.0;
            for (int k = 0; k < K; k++) {
                float a, b;
                if (order == 101) {
                    a = (transA == 111) ? A[i * lda + k] : A[k * lda + i];
                    b = (transB == 111) ? B[k * ldb + j] : B[j * ldb + k];
                } else {
                    a = (transA == 111) ? A[k * lda + i] : A[i * lda + k];
                    b = (transB == 111) ? B[j * ldb + k] : B[k * ldb + j];
                }
                sum += (double)a * (double)b;
            }
            float *cp = (order == 101) ? &C[i * ldc + j] : &C[j * ldc + i];
            *cp = (beta == 0.0f ? 0.0f : beta * (*cp)) + alpha * (float)sum;
        }
    }
}

typedef struct { unsigned long max_log2n; } mt_fftsetup;

MT_EXPORT void *vDSP_create_fftsetup(unsigned long log2n, int radix) {
    (void)radix;
    mt_fftsetup *s = calloc(1, sizeof *s);
    if (s) s->max_log2n = log2n;
    return s;
}

MT_EXPORT void vDSP_destroy_fftsetup(void *setup) { free(setup); }

MT_EXPORT void vDSP_ctoz(const DSPComplex *C, intptr_t IC, const DSPSplitComplex *Z,
                         intptr_t IZ, unsigned long N) {
    const float *p = (const float *)C;
    for (unsigned long i = 0; i < N; i++) {
        Z->realp[i * IZ] = p[i * IC];
        Z->imagp[i * IZ] = p[i * IC + 1];
    }
}

MT_EXPORT void vDSP_ztoc(const DSPSplitComplex *Z, intptr_t IZ, DSPComplex *C,
                         intptr_t IC, unsigned long N) {
    float *p = (float *)C;
    for (unsigned long i = 0; i < N; i++) {
        p[i * IC]     = Z->realp[i * IZ];
        p[i * IC + 1] = Z->imagp[i * IZ];
    }
}

static void fft_complex_rad2(double *re, double *im, size_t n, int dir) {
    /* dir = +1 -> forward exp(-2pi i k n / N); dir = -1 -> inverse exp(+2pi i k n / N) */
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    const double pi = 3.14159265358979323846;
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = (dir > 0 ? -2.0 : 2.0) * pi / (double)len;
        double wr_step = cos(ang), wi_step = sin(ang);
        for (size_t i = 0; i < n; i += len) {
            double wr = 1.0, wi = 0.0;
            size_t half = len >> 1;
            for (size_t j = 0; j < half; j++) {
                double ur = re[i + j], ui = im[i + j];
                double vr = re[i + j + half] * wr - im[i + j + half] * wi;
                double vi = re[i + j + half] * wi + im[i + j + half] * wr;
                re[i + j] = ur + vr;
                im[i + j] = ui + vi;
                re[i + j + half] = ur - vr;
                im[i + j + half] = ui - vi;
                double nwr = wr * wr_step - wi * wi_step;
                wi = wr * wi_step + wi * wr_step;
                wr = nwr;
            }
        }
    }
}

/* Apple vDSP_fft_zrip: in-place real FFT of length N = 2^log2n packed in N/2 split-complex pairs.
 * Forward (dir=+1): result is 2 * DFT(x), with DC in realp[0] and Nyquist in imagp[0].
 * Inverse (dir=-1): result is N * IDFT(X) so forward then inverse scales by 2*N. */
MT_EXPORT void vDSP_fft_zrip(void *setup, const DSPSplitComplex *C, intptr_t IC,
                             unsigned long log2n, int dir) {
    (void)setup;
    if (!C || log2n == 0 || log2n > 20) return;
    size_t N = 1ULL << log2n;
    size_t H = N >> 1;
    double *re = malloc(N * sizeof(double));
    double *im = malloc(N * sizeof(double));
    if (!re || !im) { free(re); free(im); return; }

    if (dir > 0) {
        for (size_t i = 0; i < H; i++) {
            re[2 * i]     = C->realp[i * IC];
            im[2 * i]     = 0.0;
            re[2 * i + 1] = C->imagp[i * IC];
            im[2 * i + 1] = 0.0;
        }
        fft_complex_rad2(re, im, N, +1);
        C->realp[0] = (float)(2.0 * re[0]);
        C->imagp[0] = (float)(2.0 * re[H]);
        for (size_t k = 1; k < H; k++) {
            C->realp[k * IC] = (float)(2.0 * re[k]);
            C->imagp[k * IC] = (float)(2.0 * im[k]);
        }
    } else {
        re[0] = C->realp[0]; im[0] = 0.0;
        re[H] = C->imagp[0]; im[H] = 0.0;
        for (size_t k = 1; k < H; k++) {
            double rk = C->realp[k * IC];
            double ik = C->imagp[k * IC];
            re[k] = rk;     im[k] = ik;
            re[N - k] = rk; im[N - k] = -ik;
        }
        fft_complex_rad2(re, im, N, -1);
        for (size_t i = 0; i < H; i++) {
            C->realp[i * IC] = (float)re[2 * i];
            C->imagp[i * IC] = (float)re[2 * i + 1];
        }
    }
    free(re);
    free(im);
}

MT_EXPORT void vDSP_hann_window(float *C, unsigned long N, int flag) {
    unsigned long M = (flag & 1) ? (N + 1) / 2 : N;
    double scale = (flag & 2) ? sqrt(8.0 / 3.0) : 1.0;
    const double pi = 3.14159265358979323846;
    for (unsigned long i = 0; i < M; i++)
        C[i] = (float)(0.5 * (1.0 - cos(2.0 * pi * (double)i / (double)N)) * scale);
}

MT_EXPORT void vDSP_maxvi(const float *A, intptr_t IA, float *C, unsigned long *I, unsigned long N) {
    if (!N) return;
    float best = A[0];
    unsigned long idx = 0;
    for (unsigned long i = 1; i < N; i++) {
        float v = A[i * IA];
        if (v > best) { best = v; idx = i; }
    }
    if (C) *C = best;
    if (I) *I = idx * (unsigned long)IA;
}

MT_EXPORT void vDSP_sve(const float *A, intptr_t IA, float *C, unsigned long N) {
    double s = 0.0;
    for (unsigned long i = 0; i < N; i++) s += A[i * IA];
    if (C) *C = (float)s;
}

MT_EXPORT void vDSP_svemg(const float *A, intptr_t IA, float *C, unsigned long N) {
    double s = 0.0;
    for (unsigned long i = 0; i < N; i++) s += fabs((double)A[i * IA]);
    if (C) *C = (float)s;
}

MT_EXPORT void vDSP_vclip(const float *A, intptr_t IA, const float *B, const float *C,
                          float *D, intptr_t ID, unsigned long N) {
    float lo = *B, hi = *C;
    for (unsigned long i = 0; i < N; i++) {
        float v = A[i * IA];
        if (v < lo) v = lo; else if (v > hi) v = hi;
        D[i * ID] = v;
    }
}

MT_EXPORT void vDSP_vma(const float *A, intptr_t IA, const float *B, intptr_t IB,
                        const float *C, intptr_t IC, float *D, intptr_t ID, unsigned long N) {
    for (unsigned long i = 0; i < N; i++)
        D[i * ID] = A[i * IA] * B[i * IB] + C[i * IC];
}

MT_EXPORT void vDSP_vmma(const float *A, intptr_t IA, const float *B, intptr_t IB,
                         const float *C, intptr_t IC, const float *D, intptr_t ID,
                         float *E, intptr_t IE, unsigned long N) {
    for (unsigned long i = 0; i < N; i++)
        E[i * IE] = A[i * IA] * B[i * IB] + C[i * IC] * D[i * ID];
}

MT_EXPORT void vDSP_vmsb(const float *A, intptr_t IA, const float *B, intptr_t IB,
                         const float *C, intptr_t IC, float *D, intptr_t ID, unsigned long N) {
    for (unsigned long i = 0; i < N; i++)
        D[i * ID] = A[i * IA] * B[i * IB] - C[i * IC];
}

MT_EXPORT void vDSP_vmul(const float *A, intptr_t IA, const float *B, intptr_t IB,
                         float *C, intptr_t IC, unsigned long N) {
    for (unsigned long i = 0; i < N; i++)
        C[i * IC] = A[i * IA] * B[i * IB];
}

MT_EXPORT void vDSP_vramp(const float *A, const float *B, float *C, intptr_t IC, unsigned long N) {
    double a = *A, b = *B;
    for (unsigned long i = 0; i < N; i++) C[i * IC] = (float)(a + (double)i * b);
}

/* Apple vDSP_zvcmul: C = conj(A) * B */
MT_EXPORT void vDSP_zvcmul(const DSPSplitComplex *A, intptr_t IA, const DSPSplitComplex *B,
                           intptr_t IB, const DSPSplitComplex *C, intptr_t IC, unsigned long N) {
    for (unsigned long i = 0; i < N; i++) {
        float ar = A->realp[i * IA], ai = A->imagp[i * IA];
        float br = B->realp[i * IB], bi = B->imagp[i * IB];
        C->realp[i * IC] = ar * br + ai * bi;
        C->imagp[i * IC] = ar * bi - ai * br;
    }
}

/* ============================================================================
 * 7. CoreEmoji, ICU, AppSupport, SQLite3, os_log, ObjC stubs
 * ========================================================================== */

MT_EXPORT int CEMStringContainsEmoji(const void *str) { (void)str; return 0; }
MT_EXPORT void *CEMCreateEmojiLocaleData(const void *loc) { (void)loc; return NULL; }
MT_EXPORT void *CEMEmojiTokenCopyName(const void *tok, int style) { (void)tok; (void)style; return NULL; }
MT_EXPORT void *CEMEmojiTokenCreateWithString(const void *s, const void *l) { (void)s; (void)l; return NULL; }
MT_EXPORT const void *CEMEmojiTokenGetString(const void *tok) { (void)tok; return NULL; }
MT_EXPORT void CEMEnumerateEmojiTokensInStringWithLocaleAndBlock(const void *s, CFRange r,
                                                                 const void *l, void *b) {
    (void)s; (void)r; (void)l; (void)b;
}

MT_EXPORT void *CPGetDeviceRegionCode(void) {
    return CFStringCreateWithCString(NULL, "US", 0x08000100U);
}

MT_EXPORT int u_isgraph(int32_t c) {
    if (c < 0x21 || c == 0x7F || c == 0xA0) return 0;
    return 1;
}

MT_EXPORT int32_t u_charName(int32_t code, int choice, char *buf, int32_t len, int *err) {
    (void)code; (void)choice;
    if (err) *err = 0;
    if (buf && len > 0) buf[0] = 0;
    return 0;
}

typedef struct UCharIterator UCharIterator;
struct UCharIterator {
    const void *context;
    int32_t length;
    int32_t start;
    int32_t index;
    int32_t limit;
    int32_t reservedField;
    int32_t (*getIndex)(UCharIterator *iter, int origin);
    int32_t (*move)(UCharIterator *iter, int32_t delta, int origin);
    int8_t  (*hasNext)(UCharIterator *iter);
    int8_t  (*hasPrevious)(UCharIterator *iter);
    int32_t (*current)(UCharIterator *iter);
    int32_t (*next)(UCharIterator *iter);
    int32_t (*previous)(UCharIterator *iter);
    int32_t (*reservedFn)(UCharIterator *iter, int32_t something);
    uint32_t (*getState)(const UCharIterator *iter);
    void    (*setState)(UCharIterator *iter, uint32_t state, int *err);
};

static int32_t uiter_str_getIndex(UCharIterator *iter, int origin) {
    if (!iter) return -1;
    switch (origin) {
    case 0: return iter->start;
    case 1: return iter->index;
    case 2: return iter->limit;
    case 3: return 0;
    case 4: return iter->length;
    default: return -1;
    }
}

static int32_t uiter_str_move(UCharIterator *iter, int32_t delta, int origin) {
    if (!iter) return -1;
    int32_t pos = uiter_str_getIndex(iter, origin) + delta;
    if (pos < iter->start) pos = iter->start;
    if (pos > iter->limit) pos = iter->limit;
    iter->index = pos;
    return pos;
}

static int8_t uiter_str_hasNext(UCharIterator *iter) {
    return (iter && iter->index < iter->limit) ? 1 : 0;
}

static int8_t uiter_str_hasPrev(UCharIterator *iter) {
    return (iter && iter->index > iter->start) ? 1 : 0;
}

static int32_t uiter_str_current(UCharIterator *iter) {
    if (!iter || !iter->context || iter->index >= iter->limit) return -1;
    return ((const uint16_t *)iter->context)[iter->index];
}

static int32_t uiter_str_next(UCharIterator *iter) {
    if (!iter || !iter->context || iter->index >= iter->limit) return -1;
    return ((const uint16_t *)iter->context)[iter->index++];
}

static int32_t uiter_str_prev(UCharIterator *iter) {
    if (!iter || !iter->context || iter->index <= iter->start) return -1;
    return ((const uint16_t *)iter->context)[--iter->index];
}

static uint32_t uiter_str_getState(const UCharIterator *iter) {
    return iter ? (uint32_t)iter->index : 0;
}

static void uiter_str_setState(UCharIterator *iter, uint32_t state, int *err) {
    if (err) *err = 0;
    if (iter) iter->index = (int32_t)state;
}

MT_EXPORT void uiter_setString(UCharIterator *iter, const uint16_t *s, int32_t len) {
    if (!iter) return;
    memset(iter, 0, sizeof *iter);
    iter->context = s;
    if (len < 0 && s) { len = 0; while (s[len]) len++; }
    iter->length = len;
    iter->limit = len;
    iter->getIndex = uiter_str_getIndex;
    iter->move = uiter_str_move;
    iter->hasNext = uiter_str_hasNext;
    iter->hasPrevious = uiter_str_hasPrev;
    iter->current = uiter_str_current;
    iter->next = uiter_str_next;
    iter->previous = uiter_str_prev;
    iter->getState = uiter_str_getState;
    iter->setState = uiter_str_setState;
}

MT_EXPORT int32_t unorm_next(UCharIterator *src, uint16_t *dest, int32_t destCap,
                             int mode, int32_t opts, int normalize, int *needed, int *err) {
    (void)mode; (void)opts; (void)normalize;
    if (needed) *needed = 0;
    if (err) *err = 0;
    if (!src || !src->context || src->index >= src->limit) return 0;
    const uint16_t *s = (const uint16_t *)src->context;
    uint16_t c = s[src->index++];
    int32_t n = 1;
    if (dest && destCap > 0) {
        dest[0] = c;
        if (destCap > 1) dest[1] = 0;
    }
    return n;
}

MT_EXPORT int sqlite3_open_v2(const char *f, void **db, int flags, const char *vfs) {
    (void)f; (void)flags; (void)vfs; if (db) *db = NULL; return 14;
}
MT_EXPORT int sqlite3_close(void *db) { (void)db; return 0; }
MT_EXPORT int sqlite3_prepare_v2(void *db, const char *sql, int n, void **st, const char **t) {
    (void)db; (void)sql; (void)n; (void)t; if (st) *st = NULL; return 1;
}
MT_EXPORT int sqlite3_bind_text(void *st, int i, const char *s, int n, void (*d)(void *)) {
    (void)st; (void)i; (void)s; (void)n; (void)d; return 1;
}
MT_EXPORT int sqlite3_step(void *st) { (void)st; return 101; }
MT_EXPORT int sqlite3_reset(void *st) { (void)st; return 0; }
MT_EXPORT int sqlite3_finalize(void *st) { (void)st; return 0; }
MT_EXPORT const void *sqlite3_column_blob(void *st, int i) { (void)st; (void)i; return NULL; }
MT_EXPORT int sqlite3_column_bytes(void *st, int i) { (void)st; (void)i; return 0; }
MT_EXPORT int64_t sqlite3_column_int64(void *st, int i) { (void)st; (void)i; return 0; }

MT_EXPORT int os_log_type_enabled(void *log, uint8_t type) { (void)log; (void)type; return 0; }
MT_EXPORT void _os_log_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t sz) {
    (void)dso; (void)log; (void)type; (void)fmt; (void)buf; (void)sz;
}
MT_EXPORT void _os_log_error_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t sz) {
    (void)dso; (void)log; (void)type; (void)fmt; (void)buf; (void)sz;
}
MT_EXPORT int asl_log(void *asl, void *msg, int level, const char *fmt, ...) {
    (void)asl; (void)msg; (void)level; (void)fmt; return 0;
}
MT_EXPORT void *NSClassFromString(const void *name) { (void)name; return NULL; }

/* ============================================================================
 * 8. Appletizer bridge helpers (called from native/engine.c)
 * ========================================================================== */

MT_EXPORT void atz_mt_set_dict_dir(const char *dir) {
    pthread_mutex_lock(&g_dict_lock);
    snprintf(g_dict_dir, sizeof g_dict_dir, "%s", dir ? dir : "");
    if (g_dict_bundle) {
        free(g_dict_bundle->dir);
        g_dict_bundle->dir = strdup(g_dict_dir);
    }
    pthread_mutex_unlock(&g_dict_lock);
}

MT_EXPORT void *atz_mt_create_bundle(const char *dir, const char *ident) {
    return cfbundle_new(dir, ident);
}

MT_EXPORT void *atz_mt_create_string_utf16(const uint16_t *chars, size_t len) {
    return cfstr_new_u16(chars, len);
}

MT_EXPORT void *atz_mt_create_string_utf8(const char *s) {
    return CFStringCreateWithCString(NULL, s ? s : "", 0x08000100U);
}

MT_EXPORT void *atz_mt_create_num_i64(int64_t v) {
    return CFNumberCreate(NULL, 10 /* kCFNumberLongType */, &v);
}

MT_EXPORT void *atz_mt_create_num_f32(float v) {
    return CFNumberCreate(NULL, 5 /* kCFNumberFloat32Type */, &v);
}

MT_EXPORT int atz_mt_get_num_f32(const void *num, float *out) {
    return CFNumberGetValue(num, 5, out);
}

MT_EXPORT void atz_mt_release(const void *obj) {
    CFRelease(obj);
}

MT_EXPORT void *atz_mt_create_sink(void (*on_pcm)(void *user, const int16_t *pcm, size_t nframes),
                                   void *user, int *out_sample_rate) {
    mt_sink *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->on_pcm = on_pcm;
    s->user = user;
    s->out_sample_rate = out_sample_rate;
    return s;
}

MT_EXPORT void atz_mt_destroy_sink(void *sink) {
    mt_sink *s = sink;
    if (!s) return;
    free(s->scratch);
    free(s);
}
