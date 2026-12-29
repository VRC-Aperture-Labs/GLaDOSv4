/* Ocean core runtime: memory, collections, boxing, equality, panics, startup.
 * Embedded in the compiler and compiled with each program by Clang.
 * The type descriptor layout must match the compiler's backend exactly. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <unistd.h>
#if !defined(_WIN32) && !defined(__wasm__)
#include <sys/mman.h>
#endif

/* libm-free helpers: emitted modules link without -lm. */
static int integral(double f) {
    if (f != f) return 0;
    if (f >= 9223372036854775808.0 || f <= -9223372036854775808.0) return f - f == 0;
    return (double)(int64_t)f == f;
}
typedef struct OcType OcType;
typedef struct { const char *name; const OcType *type; int64_t offset, bitOffset, bits, valueParam, unitSize, exported; } OcField;
typedef struct { const char *name; int64_t nfields; const OcField *fields; } OcVariant;
typedef struct { const char *name; void *fn; int64_t exported, pkgId; } OcMethod;
struct OcType {
    int64_t kind, size, align, bits, flags;
    const OcType *elem, *key;
    const char *name;
    int64_t nfields; const OcField *fields;
    int64_t nvariants; const OcVariant *variants;
    int64_t payloadOffset;
    int64_t nmethods; const OcMethod *methods;
    const OcType *under;
};
enum { K_INT = 1, K_FLOAT, K_BOOL, K_STRING, K_PTR, K_DYN, K_ARRAY, K_BUFFER, K_MAP, K_STRUCT, K_ENUM, K_IFACE, K_FUNC, K_BUFLIST, K_CELLLIST, K_ENVPIN, K_RESULTESC };
enum { F_SIGNED = 1, F_OWNED = 2, F_VARW = 4, F_MIXED = 8, F_NAMED = 16, F_UNION = 32, F_CFUNC = 64, F_BFLOAT = 128, F_ABI = 256 };

typedef struct OcArr { int64_t len, cap; char *data; } OcArr;
typedef struct { const OcType *t; void *data; } OcAny;
typedef struct { const char *file; int64_t line, col, caret; const char *text; } OcSite;
typedef struct OcDefer {
    struct OcDefer *next;
    void (*thunk)(struct OcDefer *, int32_t invoke);
} OcDefer;
typedef struct OcLocal { void *slot; const struct OcType *t; } OcLocal;
/* locals: the frame's owned locals (null-slot terminated), released when a
 * panic unwinds past the frame. */
typedef struct OcFrame { struct OcFrame *prev; const char *name; int64_t site; OcDefer *defers; void *jb; const OcLocal *locals; int64_t in_defer; OcDefer *active_defers; } OcFrame;
typedef struct OcBufNode { struct OcBufNode *next; void *blk; const OcType *elem; } OcBufNode;

extern const OcSite oc_sites[];
extern const int64_t oc_nsites;
__thread OcFrame *oc_top;
__thread int64_t oc_in_defer;

#define FORWARD_BIT ((int64_t)1 << 40)

static void oc_trace(const char *header, size_t length, int64_t site, OcFrame *from, int64_t traceSite);
void oc_panic(OcArr *msg, int64_t site);

/* ---------------- memory ---------------- */
static size_t checked_add(size_t a, size_t b) {
    size_t r;
    if (__builtin_add_overflow(a, b, &r)) __builtin_trap();
    return r;
}
static size_t checked_mul(size_t a, size_t b) {
    if (b && a > SIZE_MAX / b) __builtin_trap();
    return a * b;
}
static size_t checked_i64_size(int64_t n) {
    if (n < 0 || (uint64_t)n > SIZE_MAX) __builtin_trap();
    return (size_t)n;
}
static int64_t checked_i64_add(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_add_overflow(a, b, &r)) __builtin_trap();
    return r;
}
static int64_t checked_i64_mul(int64_t a, int64_t b) {
    if (a == 0 || b == 0) return 0;
    if (a > 0) {
        if (b > 0) { if (a > INT64_MAX / b) __builtin_trap(); }
        else { if (b < INT64_MIN / a) __builtin_trap(); }
    } else {
        if (b > 0) { if (a < INT64_MIN / b) __builtin_trap(); }
        else { if (a == INT64_MIN || b < INT64_MAX / a) __builtin_trap(); }
    }
    return (int64_t)((uint64_t)a * (uint64_t)b);
}
static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) __builtin_trap();
    return p;
}
static void *xcalloc(size_t count, size_t sz) {
    size_t tot = checked_mul(count, sz);
    void *p = calloc(1, tot ? tot : 1);
    if (!p) __builtin_trap();
    return p;
}
static int64_t alloc_total, alloc_count;
static int alloc_stats = -1;
static void report_allocs(void) {
    fprintf(stderr, "oc_alloc: %lld calls, %lld bytes\n",
        (long long)__atomic_load_n(&alloc_count, __ATOMIC_RELAXED),
        (long long)__atomic_load_n(&alloc_total, __ATOMIC_RELAXED));
}
static __attribute__((noinline, cold)) void init_alloc_stats(void) {
    if (__atomic_load_n(&alloc_stats, __ATOMIC_RELAXED) < 0) {
        int enabled = getenv("OC_ALLOC_STATS") != NULL;
        int expected = -1;
        if (__atomic_compare_exchange_n(&alloc_stats, &expected, enabled, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && enabled) {
            atexit(report_allocs);
        }
    }
}
static __attribute__((noinline, cold)) void record_alloc_stat_slow(int64_t n) {
    init_alloc_stats();
    if (__atomic_load_n(&alloc_stats, __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_add(&alloc_count, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&alloc_total, n, __ATOMIC_RELAXED);
    }
}
static inline void record_alloc_stat(int64_t n) {
    if (__builtin_expect(__atomic_load_n(&alloc_stats, __ATOMIC_RELAXED) != 0, 0)) {
        record_alloc_stat_slow(n);
    }
}
#ifdef _WIN32
#include <malloc.h>
/* Track over-aligned (>16) Windows allocations so oc_free calls _aligned_free
 * on them while still calling C's free() on ordinary and C-allocated pointers. */
static atomic_flag win_al_lock = ATOMIC_FLAG_INIT;
static void **win_al_tab;
static size_t win_al_cap, win_al_used, win_al_len;
static void win_al_lock_acquire(void) { while (atomic_flag_test_and_set_explicit(&win_al_lock, memory_order_acquire)) {} }
static void win_al_lock_release(void) { atomic_flag_clear_explicit(&win_al_lock, memory_order_release); }
static size_t win_al_hash(void *p) { uintptr_t x = (uintptr_t)p; x ^= x >> 16; x *= 0x45d9f3bU; return (size_t)(x ^ (x >> 16)); }
static void win_al_add(void *p) {
    win_al_lock_acquire();
    size_t len = __atomic_load_n(&win_al_len, __ATOMIC_RELAXED);
    if (win_al_used * 2 >= win_al_cap) {
        size_t ncap = win_al_cap ? (len * 4 >= win_al_cap ? win_al_cap * 2 : win_al_cap) : 64;
        void **ntab = calloc(ncap, sizeof(void *));
        if (!ntab) __builtin_trap();
        for (size_t i = 0; i < win_al_cap; i++) {
            void *q = win_al_tab[i];
            if (!q || q == (void *)1) continue;
            size_t idx = win_al_hash(q) & (ncap - 1);
            while (ntab[idx]) idx = (idx + 1) & (ncap - 1);
            ntab[idx] = q;
        }
        free(win_al_tab);
        win_al_tab = ntab;
        win_al_cap = ncap;
        win_al_used = len;
    }
    size_t idx = win_al_hash(p) & (win_al_cap - 1);
    while (win_al_tab[idx] && win_al_tab[idx] != (void *)1) idx = (idx + 1) & (win_al_cap - 1);
    if (!win_al_tab[idx]) win_al_used++;
    win_al_tab[idx] = p;
    __atomic_store_n(&win_al_len, len + 1, __ATOMIC_RELEASE);
    win_al_lock_release();
}
static int win_al_take(void *p) {
    if (!__atomic_load_n(&win_al_len, __ATOMIC_ACQUIRE)) return 0;
    win_al_lock_acquire();
    int found = 0;
    if (win_al_cap) {
        size_t idx = win_al_hash(p) & (win_al_cap - 1);
        for (size_t i = 0; i < win_al_cap; i++) {
            void *q = win_al_tab[idx];
            if (!q) break;
            if (q == p) {
                win_al_tab[idx] = (void *)1;
                size_t len = __atomic_load_n(&win_al_len, __ATOMIC_RELAXED);
                __atomic_store_n(&win_al_len, len - 1, __ATOMIC_RELEASE);
                found = 1;
                break;
            }
            idx = (idx + 1) & (win_al_cap - 1);
        }
    }
    win_al_lock_release();
    return found;
}
#endif
void *oc_alloc(int64_t n) {
    if (n < 0 || (uint64_t)n > SIZE_MAX) __builtin_trap();
    size_t sz = n == 0 ? 1 : (size_t)n;
    record_alloc_stat(n);
    void *p = calloc(1, sz);
    if (!p) __builtin_trap();
    return p;
}
void *oc_alloc_aligned(int64_t n, int64_t align) {
    if (align <= 16) return oc_alloc(n);
    if (n < 0 || (uint64_t)n > SIZE_MAX) __builtin_trap();
    size_t sz = n == 0 ? 1 : (size_t)n;
    size_t a = (size_t)align;
    if (a < sizeof(void *)) a = sizeof(void *);
    record_alloc_stat(n);
#ifdef _WIN32
    void *p = _aligned_malloc(sz, a);
    if (!p) __builtin_trap();
    memset(p, 0, sz);
    win_al_add(p);
    return p;
#elif defined(__NEWLIB__)
    extern void *memalign(size_t alignment, size_t size);
    void *p = memalign(a, sz);
    if (!p) __builtin_trap();
    memset(p, 0, sz);
    return p;
#else
    void *p = NULL;
    if (posix_memalign(&p, a, sz) != 0 || !p) __builtin_trap();
    memset(p, 0, sz);
    return p;
#endif
}
static void *oc_alloc_raw_aligned_size(size_t n, int64_t align) {
    if (n > (size_t)INT64_MAX) __builtin_trap();
    size_t sz = n == 0 ? 1 : n;
    record_alloc_stat((int64_t)n);
    if (align <= 16) {
        void *p = malloc(sz);
        if (!p) __builtin_trap();
        return p;
    }
    size_t a = (size_t)align;
    if (a < sizeof(void *)) a = sizeof(void *);
#ifdef _WIN32
    void *p = _aligned_malloc(sz, a);
    if (!p) __builtin_trap();
    win_al_add(p);
    return p;
#elif defined(__NEWLIB__)
    extern void *memalign(size_t alignment, size_t size);
    void *p = memalign(a, sz);
    if (!p) __builtin_trap();
    return p;
#else
    void *p = NULL;
    if (posix_memalign(&p, a, sz) != 0 || !p) __builtin_trap();
    return p;
#endif
}
static void *oc_alloc_size(size_t n) {
    if (n > (size_t)INT64_MAX) __builtin_trap();
    return oc_alloc((int64_t)n);
}
static void *oc_alloc_aligned_size(size_t n, int64_t align) {
    if (n > (size_t)INT64_MAX) __builtin_trap();
    return oc_alloc_aligned((int64_t)n, align);
}
static __attribute__((always_inline)) int alloc_stats_disabled(void) {
    int s = __atomic_load_n(&alloc_stats, __ATOMIC_RELAXED);
    if (__builtin_expect(s == 0, 1)) return 1;
    if (s < 0) {
        init_alloc_stats();
        return __atomic_load_n(&alloc_stats, __ATOMIC_RELAXED) == 0;
    }
    return 0;
}
#if !defined(_WIN32) && !defined(__wasm__)
#define OC_SLAB_CAP ((size_t)32 << 20)
static char *oc_slab_base;
static size_t oc_slab_off;
static int oc_slab_init_done;

static void oc_slab_init_once(void) {
    if (__atomic_exchange_n(&oc_slab_init_done, 1, __ATOMIC_ACQ_REL) == 0) {
        void *p = mmap(NULL, OC_SLAB_CAP, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
#ifdef MADV_HUGEPAGE
            madvise(p, OC_SLAB_CAP, MADV_HUGEPAGE);
#endif
            __atomic_store_n(&oc_slab_base, (char *)p, __ATOMIC_RELEASE);
        }
    }
}
static __thread char *oc_tls_slab_cur;
static __thread char *oc_tls_slab_end;
static __attribute__((noinline, cold)) void *oc_slab_refill_slow(size_t step) {
    size_t cur_off = __atomic_load_n(&oc_slab_off, __ATOMIC_RELAXED);
    if (cur_off >= OC_SLAB_CAP) return NULL;
    char *base = __atomic_load_n(&oc_slab_base, __ATOMIC_ACQUIRE);
    if (!base) {
        oc_slab_init_once();
        base = __atomic_load_n(&oc_slab_base, __ATOMIC_ACQUIRE);
        if (!base) return NULL;
    }
    size_t chunk = 65536;
    while (cur_off + chunk <= OC_SLAB_CAP) {
        if (__atomic_compare_exchange_n(&oc_slab_off, &cur_off, cur_off + chunk, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            oc_tls_slab_cur = base + cur_off + step;
            oc_tls_slab_end = base + cur_off + chunk;
            return base + cur_off;
        }
    }
    return NULL;
}
static __attribute__((always_inline)) void *oc_slab_try_alloc(size_t sz, int64_t align) {
    if (sz > 128 || align > 8 || !alloc_stats_disabled()) return NULL;
    size_t step = (sz + 7) & ~(size_t)7;
    if (step == 0) step = 8;
    char *cur = oc_tls_slab_cur;
    if (step > 64) {
        uintptr_t p = ((uintptr_t)cur + 63) & ~(uintptr_t)63;
        char *aligned = (char *)p;
        if (__builtin_expect(cur != NULL && aligned >= cur && (size_t)(oc_tls_slab_end - aligned) >= 128, 1)) {
            oc_tls_slab_cur = aligned + 128;
            return aligned;
        }
        return oc_slab_refill_slow(128);
    }
    if (__builtin_expect(cur != NULL && (size_t)(oc_tls_slab_end - cur) >= step, 1)) {
        oc_tls_slab_cur = cur + step;
        return cur;
    }
    return oc_slab_refill_slow(step);
}
#endif
void oc_free(void *p) {
    if (!p) return;
#if !defined(_WIN32) && !defined(__wasm__)
    char *base = __atomic_load_n(&oc_slab_base, __ATOMIC_ACQUIRE);
    if (base && (uintptr_t)p - (uintptr_t)base < OC_SLAB_CAP) {
        return;
    }
#endif
#ifdef _WIN32
    if (win_al_take(p)) { _aligned_free(p); return; }
#endif
    free(p);
}
void *oc_realloc(void *p, int64_t n) {
    if (n < 0 || (uint64_t)n > SIZE_MAX) __builtin_trap();
    size_t sz = n == 0 ? 1 : (size_t)n;
    void *q = realloc(p, sz);
    if (!q) __builtin_trap();
    return q;
}
void oc_trap(void) { __builtin_trap(); }

/* ---------------- strings ---------------- */
/* An array is one allocation: a 32-byte header (or the element alignment, when
 * larger, so elements stay aligned) followed by the elements and one zero
 * byte (so string data is always NUL-terminated). */
static size_t arr_hdr(int64_t align) {
    if (align <= 8) return 24;
    if (align <= 32) return 32;
    return (size_t)align;
}
static OcArr *arr_make_aligned(int64_t len, int64_t cap, int64_t es, int64_t align) {
    if (len < 0 || cap < 0 || es < 0) __builtin_trap();
    size_t hdr = arr_hdr(align);
    size_t payload = 0;
    if (cap && es) payload = checked_mul(checked_i64_size(cap), checked_i64_size(es));
    size_t nul = es == 1 ? 1 : 0;
    size_t total = checked_add(hdr, checked_add(payload, nul));
    OcArr *a = oc_alloc_aligned_size(total, align);
    a->len = len; a->cap = cap;
    a->data = (char *)a + hdr;
    return a;
}
static OcArr *arr_make_raw_aligned(int64_t len, int64_t cap, int64_t es, int64_t align) {
    if (len < 0 || cap < 0 || es < 0) __builtin_trap();
    size_t hdr = arr_hdr(align);
    size_t payload = 0;
    if (cap && es) payload = checked_mul(checked_i64_size(cap), checked_i64_size(es));
    size_t nul = es == 1 ? 1 : 0;
    size_t total = checked_add(hdr, checked_add(payload, nul));
#if !defined(_WIN32) && !defined(__wasm__)
    OcArr *a = (OcArr *)oc_slab_try_alloc(total, align);
    if (!a) a = oc_alloc_raw_aligned_size(total, align);
#else
    OcArr *a = oc_alloc_raw_aligned_size(total, align);
#endif
    a->len = len; a->cap = cap;
    a->data = (char *)a + hdr;
    if (nul) a->data[payload] = 0;
    return a;
}
static OcArr *arr_make(int64_t len, int64_t cap, int64_t es) {
    return arr_make_aligned(len, cap, es, 16);
}
static __thread OcArr *oc_arr_reuse;
__attribute__((always_inline)) OcArr *oc_str_bytes(const char *p, int64_t n) {
    if (n < 0) __builtin_trap();
    if (n == 0) return NULL;
    if (!p) __builtin_trap();
    OcArr *a = oc_arr_reuse;
    if (__builtin_expect(a != NULL && n <= a->cap && alloc_stats_disabled(), 1)) {
        oc_arr_reuse = NULL;
        a->len = n;
        memcpy(a->data, p, (size_t)n);
        a->data[n] = 0;
        return a;
    }
    a = arr_make_raw_aligned(n, n, 1, 16);
    memcpy(a->data, p, (size_t)n);
    return a;
}
__attribute__((always_inline)) void oc_str_terminate(OcArr *a) {
    if (a && a->cap >= 0) a->data[a->len] = 0;
}
OcArr *oc_str_c(const char *s) { return s ? oc_str_bytes(s, (int64_t)strlen(s)) : NULL; }
static int64_t alen(const OcArr *a) { return a ? a->len : 0; }
/* String constants are static (capacity -1) and never copied or freed. */
/* Strings stored in variables own their bytes (constants are copied too). */
OcArr *oc_str_copy(OcArr *a) {
    if (!a) return NULL;
    if (!a->len) return arr_make(0, 0, 1);
    return oc_str_bytes(a->data, a->len);
}
OcArr *oc_str_concat(OcArr *a, OcArr *b) {
    int64_t la = alen(a), lb = alen(b);
    int64_t n = checked_i64_add(la, lb);
    if (!n) return NULL;
    if (!lb) return oc_str_copy(a);
    if (!la) return oc_str_copy(b);
    OcArr *r = arr_make(n, n, 1);
    if (la) memcpy(r->data, a->data, (size_t)la);
    if (lb) memcpy(r->data + la, b->data, (size_t)lb);
    return r;
}
OcArr *oc_str_add_byte(OcArr *a, int8_t c, int64_t prepend) {
    int64_t la = alen(a);
    int64_t n = checked_i64_add(la, 1);
    OcArr *r = arr_make(n, n, 1);
    if (prepend) { r->data[0] = c; if (la) memcpy(r->data + 1, a->data, (size_t)la); }
    else { if (la) memcpy(r->data, a->data, (size_t)la); r->data[n - 1] = c; }
    return r;
}
int64_t oc_str_cmp(OcArr *a, OcArr *b) {
    int64_t la = alen(a), lb = alen(b), n = la < lb ? la : lb;
    int c = n ? memcmp(a->data, b->data, (size_t)n) : 0;
    if (c) return c < 0 ? -1 : 1;
    return la < lb ? -1 : la > lb ? 1 : 0;
}
int64_t oc_str_eq(OcArr *a, OcArr *b) {
    if (a == b) return 1;
    int64_t la = alen(a);
    if (la != alen(b)) return 0;
    return !la || !memcmp(a->data, b->data, (size_t)la);
}
/* A temporary NUL-free byte copy for C calls (string.data). */
/* A writable NUL-terminated copy of string data, for C callees. */
void *oc_str_cdup(OcArr *a) {
    int64_t n = alen(a);
    char *p = oc_alloc(checked_i64_add(n, 1));
    if (n) memcpy(p, a->data, (size_t)n);
    return p;
}
void *oc_str_cdata(OcArr *a) { return a && a->len ? a->data : (void *)""; }
__attribute__((always_inline)) void *oc_arr_data(OcArr *a) { return a ? a->data : NULL; }
__attribute__((always_inline)) int64_t oc_arr_len(OcArr *a) { return a ? a->len : 0; }
__attribute__((always_inline)) int64_t oc_arr_cap(OcArr *a) { return a ? (a->cap < 0 ? a->len : a->cap) : 0; }

/* ---------------- bounds and fatal errors ---------------- */
static void put_bytes(const char *s, size_t n) { while (n) { ssize_t w = write(2, s, n); if (w <= 0) return; s += w; n -= (size_t)w; } }
static void put(const char *s) { put_bytes(s, strlen(s)); }
static void die(void);
static void putn(int64_t v) { char b[32]; snprintf(b, sizeof b, "%lld", (long long)v); put(b); }
static const OcSite *site_of(int64_t id) {
    id &= ~FORWARD_BIT;
    if (id <= 0 || id >= oc_nsites) return NULL;
    return &oc_sites[id];
}
static void put_site(int64_t id) {
    const OcSite *s = site_of(id);
    if (!s) { put("<unknown>"); return; }
    put(s->file); put(":"); putn(s->line); put(":"); putn(s->col);
}
static void put_snippet(int64_t id) {
    const OcSite *s = site_of(id);
    if (!s || !s->text) return;
    char prefix[48]; snprintf(prefix, sizeof prefix, " %lld | ", (long long)s->line);
    put(prefix); put(s->text); put("\n");
    for (char *p = prefix; *p; p++) put(*p == '|' ? "|" : " ");
    for (int64_t i = 0; i < s->caret && s->text[i]; i++) put(s->text[i] == '\t' ? "\t" : " ");
    put("^\n");
}
/* Print the diagnostic at 'site', then the call trace from frame 'from'
 * outward. The innermost frame reports 'traceSite'. */
static void oc_trace(const char *header, size_t length, int64_t site, OcFrame *from, int64_t traceSite) {
    if (length != SIZE_MAX) put_bytes(header, length); else put(header);
    put("\n  --> "); put_site(site); put("\n");
    put_snippet(site);
    put("Call trace (most recent call first):\n");
    int64_t loc = traceSite;
    for (OcFrame *f = from; f; f = f->prev) {
        if (!f->name) continue;
        put("  at "); put(f->name); put(" ("); put_site(loc); put(")\n");
        if (f->prev) loc = f->prev->site;
    }
}
static void fatal(const char *header, int64_t site) {
    oc_trace(header, SIZE_MAX, site, oc_top, site);
    die();
}
__attribute__((cold, noinline)) void oc_lazy_frame_push(OcFrame *fr, const char *name, int64_t site) {
    fr->prev = oc_top;
    fr->name = name;
    fr->site = site;
    fr->defers = NULL;
    fr->active_defers = NULL;
    fr->jb = NULL;
    fr->locals = NULL;
    fr->in_defer = oc_in_defer;
    oc_top = fr;
}
void oc_bounds(int64_t index, int64_t length, int64_t site) {
    char b[160];
    snprintf(b, sizeof b, "Array index out of bounds: index %lld, length %lld", (long long)index, (long long)length);
    fatal(b, site);
}
void oc_slice_bounds(int64_t lo, int64_t hi, int64_t length, int64_t site) {
    char b[200];
    snprintf(b, sizeof b, "Array slice out of bounds: [%lld:%lld] with length %lld", (long long)lo, (long long)hi, (long long)length);
    fatal(b, site);
}
void oc_data_literal_bounds(int64_t lit, int64_t length, int64_t site) {
    char b[200];
    snprintf(b, sizeof b, "Array data literal too large: literal length %lld exceeds array length %lld", (long long)lit, (long long)length);
    fatal(b, site);
}
void oc_negative_length(int64_t length, int64_t site) {
    char b[120];
    snprintf(b, sizeof b, "Negative length for a runtime-sized array or buffer: %lld", (long long)length);
    fatal(b, site);
}
void oc_array_replace_bounds(int64_t site) { fatal("Array replacement exceeds the destination's storage", site); }

/* ---------------- deep copy / equality / hash ---------------- */
void oc_copy(void *dst, const void *src, const OcType *t);
void *oc_block_copy(const void *src, const OcType *elem);
void *oc_box(const OcType *t, const void *value);
void oc_arr_free(OcArr **slot, const OcType *elem);
int64_t oc_equal(const void *a, const void *b, const OcType *t);
uint64_t oc_hash(const void *p, const OcType *t);
int64_t oc_any_equal(const OcType *ta, const void *da, const OcType *tb, const void *db);
typedef struct OcMap OcMap;
OcMap *oc_map_copy(OcMap *m);
int64_t oc_map_equal(OcMap *a, OcMap *b);
void oc_buf_drop(void **head);
void oc_cell_drop(void **head);
void *oc_env_snapshot(void *env);
void oc_env_release(void *env);
uint64_t oc_env_id(void *env);
void oc_env_unpin(void *env);

static int owned(const OcType *t) { return t && (t->flags & F_OWNED); }

OcArr *oc_arr_copy(OcArr *a, const OcType *elem) {
    if (!a || !a->len) return NULL;
    int64_t es = elem->size;
    int is_owned = owned(elem);
    OcArr *r = is_owned
        ? arr_make_aligned(a->len, a->len, es, elem ? elem->align : 16)
        : arr_make_raw_aligned(a->len, a->len, es, elem ? elem->align : 16);
    size_t bytes = checked_mul(checked_i64_size(a->len), checked_i64_size(es));
    if (bytes && a->data) memcpy(r->data, a->data, bytes);
    if (is_owned) for (int64_t i = 0; i < a->len; i++) oc_copy(r->data + i * es, a->data + i * es, elem);
    return r;
}
static int64_t array_elems_offset(const OcType *elem) { int64_t a = elem->align; return a > 8 ? a : 8; }
static int64_t block_count(const void *block, const OcType *elem) {
    int64_t bytes = *(const int64_t *)block;
    return elem->size ? bytes / elem->size : 0;
}
static void read_bits(const void *base, const OcField *f, void *out, const OcType *t);
OcArr *oc_arr_new(int64_t len, int64_t es, int64_t site);

/* A packed field may hold a value below its type's alignment (SPEC §6.7.4).
 * The runtime reaches such a value through an aligned copy, so everything it
 * reads or writes inside the value is aligned: aligned_in gives the value's
 * address, or a copy's when it is misaligned, and aligned_out writes a copy
 * back (when the operation changed it) and releases it. */
typedef struct { void *p; _Alignas(16) char stack[64]; } OcAligned;
static int below_align(const void *p, const OcType *t) { return t->align > 1 && ((uintptr_t)p & (uintptr_t)(t->align - 1)) != 0; }
static void *aligned_in(OcAligned *al, const void *p, const OcType *t) {
    al->p = NULL;
    if (!below_align(p, t)) return (void *)p;
    al->p = t->size <= 64 && t->align <= 16 ? al->stack : oc_alloc_aligned_size((size_t)t->size, t->align);
    memcpy(al->p, p, (size_t)t->size);
    return al->p;
}
static void aligned_out(OcAligned *al, void *p, const OcType *t, int write) {
    if (!al->p) return;
    if (write) memcpy(p, al->p, (size_t)t->size);
    if (al->p != al->stack) oc_free(al->p);
}

/* Deep-copy owned contents of the value at dst (already shallow-copied from src). */
void oc_copy(void *dst, const void *src, const OcType *t) {
    if (dst != src) memmove(dst, src, (size_t)t->size);
    if (!owned(t)) return;
    switch (t->kind) {
    case K_STRING: *(OcArr **)dst = oc_str_copy(*(OcArr **)dst); break;
    case K_IFACE: {
        OcAny *x = dst;
        if (x->t) x->data = oc_box(x->t, x->t->kind == K_BUFFER && x->t->bits <= 0 ? (void *)&x->data :
                                   (x->t->kind == K_ARRAY && x->t->bits < 0) ? (void *)&x->data : x->data);
        break;
    }
    case K_DYN: *(OcArr **)dst = oc_arr_copy(*(OcArr *const *)src, t->elem); break;
    case K_MAP: *(OcMap **)dst = oc_map_copy(*(OcMap *const *)src); break;
    case K_FUNC: { void **pair = dst; if (pair[1]) pair[1] = oc_env_snapshot(pair[1]); break; }
    case K_ARRAY: {
        if (t->bits < 0) { /* runtime-sized/erased arrays are owned block pointers */
            void *b = *(void **)dst;
            *(void **)dst = b ? oc_block_copy(b, t->elem) : NULL;
            break;
        }
        int64_t off = array_elems_offset(t->elem), n = block_count(src, t->elem);
        for (int64_t i = 0; i < n; i++) oc_copy((char *)dst + off + i * t->elem->size, (char *)dst + off + i * t->elem->size, t->elem);
        break;
    }
    case K_BUFFER:
        if (t->bits > 0) for (int64_t i = 0; i < t->bits; i++) oc_copy((char *)dst + i * t->elem->size, (char *)dst + i * t->elem->size, t->elem);
        break;
    case K_STRUCT:
        for (int64_t i = 0; i < t->nfields; i++) {
            const OcField *f = &t->fields[i];
            if (!f->bits && owned(f->type)) {
                OcAligned al; char *q = aligned_in(&al, (char *)dst + f->offset, f->type);
                oc_copy(q, q, f->type);
                aligned_out(&al, (char *)dst + f->offset, f->type, 1);
            }
        }
        break;
    case K_ENUM: {
        int64_t tag = *(int64_t *)dst;
        if (tag < 0 || tag >= t->nvariants) break;
        const OcVariant *v = &t->variants[tag];
        for (int64_t i = 0; i < v->nfields; i++) {
            const OcField *f = &v->fields[i];
            char *p = (char *)dst + t->payloadOffset + f->offset;
            if (owned(f->type)) { OcAligned al; char *q = aligned_in(&al, p, f->type); oc_copy(q, q, f->type); aligned_out(&al, p, f->type, 1); }
        }
        break;
    }
    default: break;
    }
}

/* Zero a value in place and set the size headers of inline fixed arrays. */
static void fix_headers(char *p, const OcType *t) {
    switch (t->kind) {
    case K_ARRAY:
        if (t->bits < 0) return;
        *(int64_t *)p = t->bits * t->elem->size;
        if (t->elem->kind == K_ARRAY || t->elem->kind == K_STRUCT || t->elem->kind == K_BUFFER || t->elem->kind == K_ENUM)
            for (int64_t i = 0; i < t->bits; i++) fix_headers(p + array_elems_offset(t->elem) + i * t->elem->size, t->elem);
        break;
    case K_BUFFER:
        if (t->bits > 0 && (t->elem->kind == K_ARRAY || t->elem->kind == K_STRUCT || t->elem->kind == K_BUFFER || t->elem->kind == K_ENUM))
            for (int64_t i = 0; i < t->bits; i++) fix_headers(p + i * t->elem->size, t->elem);
        break;
    case K_STRUCT:
        for (int64_t i = 0; i < t->nfields; i++) {
            if (t->fields[i].bits) continue;
            OcAligned al; char *q = aligned_in(&al, p + t->fields[i].offset, t->fields[i].type);
            fix_headers(q, t->fields[i].type);
            aligned_out(&al, p + t->fields[i].offset, t->fields[i].type, 1);
        }
        break;
    case K_ENUM:
        if (t->nvariants > 0) for (int64_t i = 0; i < t->variants[0].nfields; i++) fix_headers(p + t->payloadOffset + t->variants[0].fields[i].offset, t->variants[0].fields[i].type);
        break;
    default: break;
    }
}
void oc_zero(void *p, const OcType *t) { memset(p, 0, (size_t)t->size); fix_headers(p, t); }
void oc_init_block(char *blk, const OcType *elem) {
    int64_t n = block_count(blk, elem), off = array_elems_offset(elem);
    for (int64_t i = 0; i < n; i++) fix_headers(blk + off + i * elem->size, elem);
}
OcArr *oc_arr_new_aligned(int64_t len, int64_t es, int64_t align, int64_t site);
OcArr *oc_arr_new_init(int64_t len, const OcType *elem, int64_t site) {
    OcArr *a = oc_arr_new_aligned(len, elem->size, elem->align, site);
    for (int64_t i = 0; i < len; i++) fix_headers(a->data + i * elem->size, elem);
    return a;
}
void oc_set_tag(void *p, int64_t tag, const OcType *t) {
    memset(p, 0, (size_t)t->size);
    *(int64_t *)p = tag;
    if (tag >= 0 && tag < t->nvariants)
        for (int64_t i = 0; i < t->variants[tag].nfields; i++) fix_headers((char *)p + t->payloadOffset + t->variants[tag].fields[i].offset, t->variants[tag].fields[i].type);
}

/* Copy a fixed-array block of runtime length into fresh heap storage. */
void *oc_block_copy(const void *src, const OcType *elem) {
    int64_t off = array_elems_offset(elem);
    int64_t bytes = src ? *(const int64_t *)src : 0;
    if (bytes < 0) __builtin_trap();
    char *r = oc_alloc_aligned(checked_i64_add(off, bytes), elem->align);
    if (src) memcpy(r, src, checked_i64_size(checked_i64_add(off, bytes)));
    else *(int64_t *)r = 0;
    if (owned(elem)) {
        int64_t n = elem->size ? bytes / elem->size : 0;
        for (int64_t i = 0; i < n; i++) oc_copy(r + off + i * elem->size, r + off + i * elem->size, elem);
    }
    return r;
}
void oc_block_copy_elems(void *blk, const OcType *elem) {
    if (!blk || !elem || !owned(elem)) return;
    int64_t off = array_elems_offset(elem);
    int64_t n = block_count(blk, elem);
    for (int64_t i = 0; i < n; i++) {
        char *p = (char *)blk + off + i * elem->size;
        oc_copy(p, p, elem);
    }
}
void *oc_block_new(int64_t count, const OcType *elem) {
    if (count < 0) __builtin_trap();
    int64_t off = array_elems_offset(elem);
    int64_t payload = checked_i64_mul(count, elem->size);
    char *r = oc_alloc_aligned(checked_i64_add(off, payload), elem->align);
    *(int64_t *)r = payload;
    return r;
}

static int64_t sext_bits(uint64_t v, int64_t bits) {
    if (bits >= 64) return (int64_t)v;
    uint64_t m = (uint64_t)1 << (bits - 1);
    v &= ((uint64_t)1 << bits) - 1;
    return (int64_t)((v ^ m) - m);
}
/* Loads go through memcpy: a packed field (SPEC 6.7.4) may be misaligned, and
 * strict-alignment hardware traps on an ordinary access to it. */
static uint64_t load_u(const void *p, int64_t size) {
    uint64_t v = 0;
    memcpy(&v, p, (size_t)(size > 8 ? 8 : size));
    return v;
}

/* oc_load_float reads a float of any width as a double: f16 (IEEE half) and
 * bf16 (descriptor flag 128) are decoded from their bits, which every value
 * of either survives exactly. */
/* make_double rounds (m + sticky) * 2^e2 to the nearest double (ties to
 * even), with subnormals and overflow, without libm. */
static double make_double(int neg, int64_t e2, uint64_t m, int sticky) {
    union { uint64_t u; double d; } r;
    uint64_t sign = neg ? (uint64_t)1 << 63 : 0;
    if (!m) { r.u = sign; return r.d; }
    int lead = 63; while (!(m >> lead)) lead--;
    int64_t top = e2 + lead;                       /* exponent of the leading bit */
    int64_t lsb = (top > -1022 ? top : -1022) - 52; /* exponent of the last kept bit */
    int64_t sh = lsb - e2;
    uint64_t q;
    if (sh <= 0) q = m << -sh;
    else if (sh > 64) q = 0, sticky = 1;
    else {
        uint64_t half = (uint64_t)1 << (sh - 1);
        uint64_t rest = sh == 64 ? m : m & (((uint64_t)1 << sh) - 1);
        q = sh == 64 ? 0 : m >> sh;
        if (rest > half || (rest == half && (sticky || (q & 1)))) q++;
        else if (rest == half && !sticky && !(q & 1)) {}
    }
    if (q >> 53) { q >>= 1; lsb++; }
    if (q && lsb + 52 > 1023) { r.u = sign | 0x7ff0000000000000ULL; return r.d; }
    if (q >> 52) r.u = sign | ((uint64_t)(lsb + 52 + 1023) << 52) | (q & 0xfffffffffffffULL);
    else r.u = sign | q;   /* subnormal */
    return r.d;
}

/* wide_parts splits an f80 or f128 into its sign, biased exponent, and the
 * top 64 bits of its significand (integer bit first), with a sticky flag for
 * f128's lower bits; nan reports a NaN. */
static void wide_parts(const OcType *t, const void *p, int *neg, int *exp, uint64_t *m, int *sticky, int *nan) {
    unsigned char b[16]; memcpy(b, p, 16);
    uint64_t lo, hi; memcpy(&lo, b, 8); memcpy(&hi, b + 8, 8);
    if (t->bits == 80) {
        uint16_t se = (uint16_t)hi;
        *neg = se >> 15; *exp = se & 0x7fff; *m = lo; *sticky = 0;
        *nan = *exp == 0x7fff && (lo & 0x7fffffffffffffffULL) != 0;
        return;
    }
    *neg = (int)(hi >> 63); *exp = (int)((hi >> 48) & 0x7fff);
    uint64_t fhi = hi & 0xffffffffffffULL;
    *nan = *exp == 0x7fff && (fhi || lo);
    *m = (*exp ? (uint64_t)1 << 63 : 0) | (fhi << 15) | (lo >> 49);
    *sticky = (lo & (((uint64_t)1 << 49) - 1)) != 0;
}

static double wide_to_double(const OcType *t, const void *p) {
    int neg, exp, sticky, nan; uint64_t m;
    wide_parts(t, p, &neg, &exp, &m, &sticky, &nan);
    union { uint64_t u; double d; } r;
    if (exp == 0x7fff) { r.u = (neg ? (uint64_t)1 << 63 : 0) | 0x7ff0000000000000ULL | (nan ? 0x8000000000000ULL : 0); return r.d; }
    /* both formats: bias 16383, and the 64 bits hold 2^63 at the integer bit */
    int64_t e = exp ? exp - 16383 : 1 - 16383;
    return make_double(neg, e - 63, m, sticky);
}

/* wide_equal_float compares two f80 or f128 values exactly: ±0 are equal, a
 * NaN equals nothing, and f80's padding bytes are ignored. */
static int wide_equal_float(const OcType *t, const void *a, const void *b) {
    int na, ea, sa, xa, nb, eb, sb, xb; uint64_t ma, mb;
    wide_parts(t, a, &na, &ea, &ma, &sa, &xa);
    wide_parts(t, b, &nb, &eb, &mb, &sb, &xb);
    if (xa || xb) return 0;
    int za = ea == 0 && ma == 0 && !sa, zb = eb == 0 && mb == 0 && !sb;
    if (t->bits == 128) {
        uint64_t la, lb; memcpy(&la, a, 8); memcpy(&lb, b, 8);
        za = za && la == 0; zb = zb && lb == 0;
        if (za || zb) return za && zb;
        uint64_t ha, hb; memcpy(&ha, (const char *)a + 8, 8); memcpy(&hb, (const char *)b + 8, 8);
        return la == lb && ha == hb;
    }
    if (za || zb) return za && zb;
    return na == nb && ea == eb && ma == mb;
}

static double oc_load_float(const OcType *t, const void *p) {
    if (t->bits == 32) { float f; memcpy(&f, p, sizeof f); return f; }
    if (t->bits == 80 || t->bits == 128) return wide_to_double(t, p);
    if (t->bits != 16) { double d; memcpy(&d, p, sizeof d); return d; }
    uint16_t h; memcpy(&h, p, 2);
    if (t->flags & 128) { uint32_t w = (uint32_t)h << 16; float f; memcpy(&f, &w, 4); return f; }
    /* rebuild the same value as float bits */
    uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 1023, w;
    if (e == 31) w = sign | 0x7f800000u | (m << 13);
    else if (e != 0) w = sign | ((e + 112) << 23) | (m << 13);
    else if (m == 0) w = sign;
    else {
        uint32_t fe = 113;   /* a subnormal half: normalize it */
        while (!(m & 1024)) { m <<= 1; fe--; }
        w = sign | (fe << 23) | ((m & 1023) << 13);
    }
    float f; memcpy(&f, &w, 4);
    return f;
}

/* Numeric view of a boxed number for exact cross-type comparison. */
typedef struct { int kind; /* 0 int, 1 float */ int neg; uint64_t mag[4]; int wide; double f; long double ld; } Num;
static int num_of(const OcType *t, const void *p, int64_t *ival, uint64_t *uval, double *fval, int *isunsigned) {
    if (t->kind == K_FLOAT) { *fval = oc_load_float(t, p); return 2; }
    if (t->kind == K_BOOL) return 0;
    if (t->kind != K_INT) return 0;
    if (t->bits > 64) return 3;
    uint64_t raw = load_u(p, t->size);
    if (t->bits < 64) raw &= ((uint64_t)1 << t->bits) - 1;
    if (t->flags & F_SIGNED) { *ival = sext_bits(raw, t->bits); *isunsigned = 0; }
    else { *uval = raw; *isunsigned = 1; }
    return 1;
}
static int wide_is_neg(const OcType *t, const void *p) {
    if (!(t->flags & F_SIGNED) || t->bits <= 0) return 0;
    int64_t n = (t->bits + 7) / 8;
    int top = (int)((t->bits - 1) % 8);
    return (((const unsigned char *)p)[n - 1] >> top) & 1;
}
static int wide_byte(const OcType *t, const void *p, int64_t idx, int neg) {
    int64_t n = (t->bits + 7) / 8;
    if (idx >= n) return neg ? 0xff : 0;
    unsigned char c = ((const unsigned char *)p)[idx];
    int64_t bits_in_byte = t->bits - idx * 8;
    if (bits_in_byte < 8) {
        unsigned int mask = (1u << bits_in_byte) - 1u;
        c = (unsigned char)((c & mask) | (neg ? (~mask & 0xffu) : 0u));
    }
    return c;
}
static int wide_equal(const OcType *ta, const void *a, const OcType *tb, const void *b) {
    int neg_a = wide_is_neg(ta, a), neg_b = wide_is_neg(tb, b);
    if (neg_a != neg_b) return 0;
    int64_t na = (ta->bits + 7) / 8, nb = (tb->bits + 7) / 8, n = na > nb ? na : nb;
    for (int64_t i = 0; i < n; i++) {
        if (wide_byte(ta, a, i, neg_a) != wide_byte(tb, b, i, neg_b)) return 0;
    }
    return 1;
}
/* Portable 128-bit unsigned helpers (32-bit arm-none-eabi-gcc lacks __int128). */
typedef struct { uint64_t lo, hi; } oc_u128;
static inline oc_u128 oc_u128_from(uint64_t lo) { oc_u128 r = {lo, 0}; return r; }
static inline oc_u128 oc_u128_make(uint64_t hi, uint64_t lo) { oc_u128 r = {lo, hi}; return r; }
static inline int oc_u128_nz(oc_u128 x) { return (x.lo | x.hi) != 0; }
static inline oc_u128 oc_u128_or(oc_u128 a, oc_u128 b) { oc_u128 r = {a.lo | b.lo, a.hi | b.hi}; return r; }
static inline oc_u128 oc_u128_shl(oc_u128 x, int k) {
    if (k <= 0) return x;
    if (k >= 128) return oc_u128_make(0, 0);
    if (k >= 64) return oc_u128_make(x.lo << (k - 64), 0);
    return oc_u128_make((x.hi << k) | (x.lo >> (64 - k)), x.lo << k);
}
static inline oc_u128 oc_u128_shr(oc_u128 x, int k) {
    if (k <= 0) return x;
    if (k >= 128) return oc_u128_make(0, 0);
    if (k >= 64) return oc_u128_make(0, x.hi >> (k - 64));
    return oc_u128_make(x.hi >> k, (x.lo >> k) | (x.hi << (64 - k)));
}

/* Exact comparison of a wide integer with a double. */
static int wide_scaled_equal(const OcType *t, const void *v, int fneg, oc_u128 m, int64_t shift);
static int wide_float_equal(const OcType *t, const void *v, double f) {
    if (f != f || f - f != 0) return 0;          /* NaN or infinity */
    if (!integral(f)) return 0;
    double af = f < 0 ? -f : f;
    uint64_t bitsf; memcpy(&bitsf, &af, 8);      /* af = m * 2^shift, from the IEEE fields */
    int exp = (int)((bitsf >> 52) & 0x7ff);
    uint64_t m = bitsf & ((1ull << 52) - 1); int shift;
    if (exp == 0) shift = -1074; else { m |= 1ull << 52; shift = exp - 1075; }
    return wide_scaled_equal(t, v, f < 0, oc_u128_from(m), shift);
}
/* wide_scaled_equal compares the wide integer at v with (fneg ? -1 : 1) *
 * m * 2^shift exactly. */
static int wide_scaled_equal(const OcType *t, const void *v, int fneg, oc_u128 m, int64_t shift) {
    int64_t n = (t->bits + 7) / 8;
    unsigned char stack_mag[256];
    size_t mag_sz = checked_add(checked_i64_size(n), 1);
    unsigned char *mag = mag_sz <= sizeof(stack_mag) ? stack_mag : xmalloc(mag_sz);
    const unsigned char *bytes = v;
    int neg = 0;
    memcpy(mag, bytes, (size_t)n); mag[n] = 0;
    int top = (int)((t->bits - 1) % 8);
    if (t->flags & F_SIGNED) {
        neg = (bytes[n - 1] >> top) & 1;
        if (neg) {                               /* two's complement magnitude */
            for (int top_bits = top + 1; top_bits < 8; top_bits++) mag[n - 1] |= (unsigned char)(1 << top_bits);
            int carry = 1;
            for (int64_t i = 0; i < n; i++) { int x = (unsigned char)~mag[i] + carry; mag[i] = (unsigned char)x; carry = x >> 8; }
        } else if (top < 7) mag[n - 1] &= (unsigned char)((1 << (top + 1)) - 1);
    } else if (top < 7) mag[n - 1] &= (unsigned char)((1 << (top + 1)) - 1);
    if (oc_u128_nz(m) && fneg != neg) { if (mag != stack_mag) free(mag); return 0; }
    if (!oc_u128_nz(m)) shift = 0;
    while (shift < 0 && oc_u128_nz(m) && !(m.lo & 1)) { m = oc_u128_shr(m, 1); shift++; }
    if (shift < 0) { if (mag != stack_mag) free(mag); return 0; }
    /* compare mag with m << shift byte by byte */
    int64_t total = n + 1 > (shift + 128) / 8 + 2 ? n + 1 : (shift + 128) / 8 + 2;
    int eq = 1;
    for (int64_t i = 0; i < total; i++) {
        int64_t bit = i * 8 - shift;            /* bits of m landing in byte i */
        unsigned int want = 0;
        for (int k = 0; k < 8; k++) { int64_t mb = bit + k; if (mb >= 0 && mb < 128 && (oc_u128_shr(m, (int)mb).lo & 1)) want |= 1u << k; }
        unsigned int have = i <= n ? mag[i] : 0;
        if (have != want) { eq = 0; break; }
    }
    if (mag != stack_mag) free(mag);
    return eq;
}
/* to_wide writes, exactly, the f80 or f128 (t) whose value is sign * m *
 * 2^e2 (m != 0, at most 64 bits, and in range: every double, 64-bit integer
 * and f80 value is exact in f128, and every double and integer in f80). */
static void to_wide(const OcType *t, int neg, uint64_t m, int64_t e2, unsigned char out[16]) {
    memset(out, 0, 16);
    int lead = 63; while (!(m >> lead)) lead--;
    if (e2 + lead + 16383 <= 0) {
        /* below the normal range: a subnormal with exponent field 0, its
           significand the value in units of the smallest subnormal (2^-16445
           in f80, 2^-16494 in f128); exact for every f80 and binary64 value */
        uint16_t sign = neg ? 0x8000u : 0;
        if (t->bits == 80) {
            uint64_t mant = e2 + 16445 >= 0 ? m << (e2 + 16445) : m >> -(e2 + 16445);
            memcpy(out, &mant, 8); memcpy(out + 8, &sign, 2);
            return;
        }
        oc_u128 v = e2 + 16494 >= 0 ? oc_u128_shl(oc_u128_from(m), (int)(e2 + 16494)) : oc_u128_from(m >> -(e2 + 16494));
        v = oc_u128_or(v, oc_u128_shl(oc_u128_from(sign), 112));
        memcpy(out, &v.lo, 8); memcpy(out + 8, &v.hi, 8);
        return;
    }
    uint64_t exp = (uint64_t)(e2 + lead + 16383);
    uint64_t se = (neg ? 0x8000u : 0) | exp;
    if (t->bits == 80) {
        uint64_t mant = m << (63 - lead);
        memcpy(out, &mant, 8); uint16_t h = (uint16_t)se; memcpy(out + 8, &h, 2);
        return;
    }
    oc_u128 frac = oc_u128_shl(oc_u128_from(m & ~((uint64_t)1 << lead)), 112 - lead);
    oc_u128 v = oc_u128_or(oc_u128_shl(oc_u128_from(se), 112), frac);
    memcpy(out, &v.lo, 8); memcpy(out + 8, &v.hi, 8);
}

/* wide_of_double writes double x exactly as the f80 or f128 type t. */
static void wide_of_double(const OcType *t, double x, unsigned char out[16]) {
    union { double d; uint64_t u; } c; c.d = x;
    int neg = (int)(c.u >> 63), e = (int)((c.u >> 52) & 0x7ff); uint64_t f = c.u & 0xfffffffffffffULL;
    if (e == 0x7ff || (e == 0 && f == 0)) {
        /* infinity, NaN or zero: keep the class */
        memset(out, 0, 16);
        uint16_t se = (uint16_t)((neg ? 0x8000u : 0) | (e ? 0x7fff : 0));
        if (t->bits == 80) { uint64_t mant = e ? 0x8000000000000000ULL | (f << 11) : 0; memcpy(out, &mant, 8); memcpy(out + 8, &se, 2); }
        else { uint64_t hi = ((uint64_t)se << 48) | (f >> 4), lo = f << 60; memcpy(out, &lo, 8); memcpy(out + 8, &hi, 8); }
        return;
    }
    if (e == 0) to_wide(t, neg, f, -1074, out);
    else to_wide(t, neg, f | ((uint64_t)1 << 52), e - 1075, out);
}

/* wide_numeric_equal compares a wide float with another number exactly, by
 * writing the other in the wide format (an integer wider than 64 bits is
 * compared with the wide value's exact significand and exponent). */
static int wide_numeric_equal(const OcType *tw, const void *w, const OcType *to, const void *o) {
    unsigned char tmp[16];
    if (to->kind == K_FLOAT && (to->bits == 80 || to->bits == 128)) {
        if (to->bits == tw->bits) return wide_equal_float(tw, w, o);
        /* f80 against f128: write the f80 as an f128 */
        const OcType *t80 = tw->bits == 80 ? tw : to, *t128 = tw->bits == 80 ? to : tw;
        const void *p80 = tw->bits == 80 ? w : o, *p128 = tw->bits == 80 ? o : w;
        int neg, exp, sticky, nan; uint64_t m;
        wide_parts(t80, p80, &neg, &exp, &m, &sticky, &nan);
        if (nan) return 0;
        if (exp == 0x7fff || m == 0) wide_of_double(t128, wide_to_double(t80, p80), tmp);
        else to_wide(t128, neg, m, (exp ? exp : 1) - 16383 - 63, tmp);
        return wide_equal_float(t128, p128, tmp);
    }
    int64_t iv = 0; uint64_t uv = 0; double fv = 0; int us = 0;
    int k = num_of(to, o, &iv, &uv, &fv, &us);
    if (k == 1) {
        uint64_t mag = us ? uv : (iv < 0 ? (uint64_t)0 - (uint64_t)iv : (uint64_t)iv);
        if (!mag) { memset(tmp, 0, 16); return wide_equal_float(tw, w, tmp); }
        to_wide(tw, !us && iv < 0, mag, 0, tmp);
        return wide_equal_float(tw, w, tmp);
    }
    if (k == 2) { wide_of_double(tw, fv, tmp); return wide_equal_float(tw, w, tmp); }
    if (k != 3) return 0;
    /* an integer wider than 64 bits: compare with the wide float's exact
     * value, sign * significand * 2^e2 */
    uint64_t lo, hi; memcpy(&lo, w, 8); memcpy(&hi, (const char *)w + 8, 8);
    int neg, exp; oc_u128 sig; int64_t e2;
    if (tw->bits == 80) {
        uint16_t se = (uint16_t)hi;
        neg = se >> 15; exp = se & 0x7fff;
        sig = oc_u128_from(lo); e2 = (exp ? exp : 1) - 16383 - 63;
    } else {
        neg = (int)(hi >> 63); exp = (int)((hi >> 48) & 0x7fff);
        sig = oc_u128_make(hi & 0xffffffffffffULL, lo);
        if (exp) sig.hi |= (uint64_t)1 << 48;
        e2 = (exp ? exp : 1) - 16383 - 112;
    }
    if (exp == 0x7fff) return 0;   /* infinity or NaN */
    return wide_scaled_equal(to, o, neg, sig, e2);
}

static int numeric_equal(const OcType *ta, const void *a, const OcType *tb, const void *b) {
    if (ta->kind == K_FLOAT && (ta->bits == 80 || ta->bits == 128)) return wide_numeric_equal(ta, a, tb, b);
    if (tb->kind == K_FLOAT && (tb->bits == 80 || tb->bits == 128)) return wide_numeric_equal(tb, b, ta, a);
    int64_t ia = 0, ib = 0; uint64_t ua = 0, ub = 0; double fa = 0, fb = 0; int sa = 0, sb = 0;
    int ka = num_of(ta, a, &ia, &ua, &fa, &sa), kb = num_of(tb, b, &ib, &ub, &fb, &sb);
    if (ka == 3 || kb == 3) {
        if (ka == 3 && kb == 3) return wide_equal(ta, a, tb, b);
        /* wide vs narrow: compare via 64-bit when the wide value fits */
        const OcType *tw = ka == 3 ? ta : tb; const void *w = ka == 3 ? a : b;
        int64_t n = (tw->bits + 7) / 8;
        int neg = wide_is_neg(tw, w);
        int other = ka == 3 ? kb : ka;
        if (other == 2) { double kf2 = 0; int64_t x1 = 0; uint64_t x2 = 0; int x3 = 0; num_of(ka == 3 ? tb : ta, ka == 3 ? b : a, &x1, &x2, &kf2, &x3); return wide_float_equal(tw, w, kf2); }
        for (int64_t i = 8; i < n; i++) if (wide_byte(tw, w, i, neg) != (neg ? 0xff : 0)) return 0;
        uint64_t low = load_u(w, 8);
        int64_t ki = 0; uint64_t ku = 0; double kf = 0; int ks = 0;
        if (other == 1) {
            num_of(ka == 3 ? tb : ta, ka == 3 ? b : a, &ki, &ku, &kf, &ks);
            if (ks) return !neg && low == ku;
            return neg ? ((int64_t)low < 0 && (int64_t)low == ki) : (low <= (uint64_t)INT64_MAX && (int64_t)low == ki);
        }
        return 0;
    }
    if (ka == 2 || kb == 2) {
        if (ka == 2 && kb == 2) return fa == fb;
        double f = ka == 2 ? fa : fb;
        int us = ka == 2 ? sb : sa; int64_t iv = ka == 2 ? ib : ia; uint64_t uv = ka == 2 ? ub : ua;
        if (!integral(f)) return 0;
        if (us) return f >= 0 && f < 18446744073709551616.0 && (uint64_t)f == uv;
        return f >= -9223372036854775808.0 && f < 9223372036854775808.0 && (int64_t)f == iv;
    }
    if (ka == 1 && kb == 1) {
        if (sa && sb) return ua == ub;
        if (!sa && !sb) return ia == ib;
        if (sa) return ib >= 0 && (uint64_t)ib == ua;
        return ia >= 0 && (uint64_t)ia == ub;
    }
    return 0;
}
static int is_number(const OcType *t) { return t && (t->kind == K_INT || t->kind == K_FLOAT); }

static uint64_t mix(uint64_t h) { h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL; h ^= h >> 33; return h; }
static __attribute__((always_inline)) uint64_t hash_bytes(const void *p, int64_t n) {
    const unsigned char *b = (const unsigned char *)p;
    uint64_t h = (uint64_t)n * 0x9e3779b97f4a7c15ULL;
    if (n == 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        uint64_t x = (w ^ (w >> 32)) * 11400714819323198485ULL;
        return (x >> 44) | (x << 20);
    }
    int64_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h = (h ^ w) * 0x517cc1b727220a95ULL;
        h = (h << 31) | (h >> 33);
    }
    if (i < n) {
        uint64_t tail = 0;
        int64_t rem = n - i;
        if (rem >= 4) { uint32_t w4; memcpy(&w4, b + i, 4); tail = w4; i += 4; rem -= 4; }
        if (rem >= 2) { uint16_t w2; memcpy(&w2, b + i, 2); tail = (tail << 16) | w2; i += 2; rem -= 2; }
        if (rem == 1) { tail = (tail << 8) | b[i]; }
        h = (h ^ tail) * 0x517cc1b727220a95ULL;
    }
    return mix(h);
}
static uint64_t hash_twos_comp(const unsigned char *b, int64_t n, int neg) {
    int64_t used = n;
    while (used > 1) {
        unsigned char top = b[used - 1];
        unsigned char prev = b[used - 2];
        if (neg && top == 0xff && (prev & 0x80)) used--;
        else if (!neg && top == 0x00) used--;
        else break;
    }
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)(neg ? 1 : 0);
    for (int64_t i = 0; i < used; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return mix(h);
}
static uint64_t hash_float_exact(int neg, oc_u128 m, int64_t shift) {
    uint64_t mlo = m.lo, mhi = m.hi;
    int tz = mlo ? __builtin_ctzll(mlo) : 64 + __builtin_ctzll(mhi);
    m = oc_u128_shr(m, tz);
    shift += tz;
    mlo = m.lo; mhi = m.hi;
    if (shift >= 0) {
        int blen = mhi ? 128 - __builtin_clzll(mhi) : 64 - __builtin_clzll(mlo);
        int64_t tot = shift + blen;
        if (!neg && tot <= 64) return mix(mlo << shift);
        if (neg && (tot <= 63 || (mhi == 0 && mlo == 1 && shift == 63))) {
            uint64_t mag = mlo << shift;
            return mix((uint64_t)0 - mag);
        }
        int64_t nbytes = (tot + 7) / 8 + 1;
        unsigned char stack_buf[256];
        size_t buf_sz = checked_i64_size(nbytes);
        unsigned char *buf = buf_sz <= sizeof(stack_buf) ? stack_buf : xmalloc(buf_sz);
        memset(buf, 0, buf_sz);
        for (int64_t i = 0; i < nbytes; i++) {
            int64_t bit = i * 8 - shift;
            unsigned char b = 0;
            if (bit >= 0 && bit < 128) b = (unsigned char)oc_u128_shr(m, (int)bit).lo;
            else if (bit < 0 && bit > -8) b = (unsigned char)(m.lo << (-bit));
            buf[i] = b;
        }
        if (neg) {
            int carry = 1;
            for (int64_t i = 0; i < nbytes; i++) {
                int x = (unsigned char)~buf[i] + carry;
                buf[i] = (unsigned char)x;
                carry = x >> 8;
            }
        }
        uint64_t h = hash_twos_comp(buf, nbytes, neg);
        if (buf != stack_buf) free(buf);
        return h;
    }
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(neg ? 1 : 0);
    h = mix(h ^ mlo);
    h = mix(h ^ mhi);
    h = mix(h ^ (uint64_t)shift);
    return h;
}
static uint64_t hash_float(const OcType *t, const void *p) {
    if (t->bits == 80) {
        unsigned char b[16]; memcpy(b, p, 16);
        uint64_t lo, hi; memcpy(&lo, b, 8); memcpy(&hi, b + 8, 8);
        uint16_t se = (uint16_t)hi;
        int neg = se >> 15, exp = se & 0x7fff;
        if (exp == 0x7fff) {
            if ((lo & 0x7fffffffffffffffULL) != 0) return mix(0x7ff8000000000001ULL ^ 0x9e3779b97f4a7c15ULL);
            return mix((neg ? 0xfff0000000000000ULL : 0x7ff0000000000000ULL) ^ 0x9e3779b97f4a7c15ULL);
        }
        if (lo == 0) return mix(0);
        int64_t shift = (exp ? exp - 16383 : 1 - 16383) - 63;
        return hash_float_exact(neg, oc_u128_from(lo), shift);
    }
    if (t->bits == 128) {
        unsigned char b[16]; memcpy(b, p, 16);
        uint64_t lo, hi; memcpy(&lo, b, 8); memcpy(&hi, b + 8, 8);
        int neg = (int)(hi >> 63), exp = (int)((hi >> 48) & 0x7fff);
        uint64_t fhi = hi & 0xffffffffffffULL;
        if (exp == 0x7fff) {
            if (fhi || lo) return mix(0x7ff8000000000001ULL ^ 0x9e3779b97f4a7c15ULL);
            return mix((neg ? 0xfff0000000000000ULL : 0x7ff0000000000000ULL) ^ 0x9e3779b97f4a7c15ULL);
        }
        oc_u128 m = oc_u128_make(fhi, lo);
        if (exp) m.hi |= (uint64_t)1 << 48;
        if (!oc_u128_nz(m)) return mix(0);
        int64_t shift = (exp ? exp - 16383 : 1 - 16383) - 112;
        return hash_float_exact(neg, m, shift);
    }
    double fv = oc_load_float(t, p);
    if (fv != fv) return mix(0x7ff8000000000001ULL ^ 0x9e3779b97f4a7c15ULL);
    if (fv == 0) return mix(0);
    uint64_t bits; memcpy(&bits, &fv, 8);
    int neg = (int)(bits >> 63), exp = (int)((bits >> 52) & 0x7ff);
    if (exp == 0x7ff) return mix((neg ? 0xfff0000000000000ULL : 0x7ff0000000000000ULL) ^ 0x9e3779b97f4a7c15ULL);
    uint64_t m = bits & ((1ULL << 52) - 1);
    int64_t shift = exp ? exp - 1075 : -1074;
    if (exp) m |= (uint64_t)1 << 52;
    return hash_float_exact(neg, oc_u128_from(m), shift);
}
static uint64_t hash_number(const OcType *t, const void *p) {
    if (t->kind == K_FLOAT) return hash_float(t, p);
    int64_t iv = 0; uint64_t uv = 0; double fv = 0; int us = 0;
    int k = num_of(t, p, &iv, &uv, &fv, &us);
    if (k == 1) return mix(us ? uv : (uint64_t)iv);
    if (k == 3) {
        int64_t n = (t->bits + 7) / 8;
        int neg = wide_is_neg(t, p);
        int fits = 1;
        for (int64_t i = 8; i < n; i++) if (wide_byte(t, p, i, neg) != (neg ? 0xff : 0)) { fits = 0; break; }
        uint64_t low = load_u(p, 8);
        if (fits && (!neg || (int64_t)low < 0)) return mix(low);
        unsigned char stack_buf[256];
        size_t buf_sz = checked_i64_size(n);
        unsigned char *buf = buf_sz <= sizeof(stack_buf) ? stack_buf : xmalloc(buf_sz);
        for (int64_t i = 0; i < n; i++) buf[i] = (unsigned char)wide_byte(t, p, i, neg);
        uint64_t h = hash_twos_comp(buf, n, neg);
        if (buf != stack_buf) free(buf);
        return h;
    }
    return 0;
}

uint64_t oc_any_hash(const OcType *t, const void *d) {
    if (!t) return 7;
    if (is_number(t)) return hash_number(t, d);
    if (t->kind == K_BUFFER && t->bits <= 0) return mix((uint64_t)(uintptr_t)d);
    if (t->kind == K_ARRAY && t->bits < 0) return mix(oc_hash(&d, t) + (uint64_t)(uintptr_t)t);
    return mix(oc_hash(d, t) + (uint64_t)(uintptr_t)t);
}

uint64_t oc_hash(const void *p, const OcType *t) {
    switch (t->kind) {
    case K_INT: case K_FLOAT: return hash_number(t, p);
    case K_BOOL: return mix(*(const unsigned char *)p & 1);
    case K_STRING: case K_DYN: {
        const OcArr *a = *(OcArr *const *)p;
        if (!a || !a->len) return 3;
        if (t->kind == K_STRING || (t->elem->kind == K_INT && t->elem->size == 1 && t->elem->bits == 8)) return hash_bytes(a->data, a->len);
        uint64_t h = 5;
        for (int64_t i = 0; i < a->len; i++) h = mix(h * 31 + oc_hash(a->data + i * t->elem->size, t->elem));
        return h;
    }
    case K_PTR: return mix(load_u(p, t->size));
    case K_FUNC: { void *const *pair = p; uint64_t k[2] = { (uint64_t)(uintptr_t)pair[0], oc_env_id(pair[1]) }; return hash_bytes(k, sizeof k); }
    case K_ARRAY: {
        if (t->bits < 0) { p = *(void *const *)p; if (!p) return 11; }
        int64_t off = array_elems_offset(t->elem), n = block_count(p, t->elem); uint64_t h = 11;
        for (int64_t i = 0; i < n; i++) h = mix(h * 31 + oc_hash((const char *)p + off + i * t->elem->size, t->elem));
        return h;
    }
    case K_BUFFER: {
        if (t->bits <= 0) return mix(load_u(p, t->size));
        uint64_t h = 13;
        for (int64_t i = 0; i < t->bits; i++) h = mix(h * 31 + oc_hash((const char *)p + i * t->elem->size, t->elem));
        return h;
    }
    case K_STRUCT: {
        if (t->flags & F_UNION) return mix(hash_bytes(p, t->size) + 17); /* fields overlap: hash the storage */
        uint64_t h = 17;
        for (int64_t i = 0; i < t->nfields; i++) {
            const OcField *f = &t->fields[i];
            if (f->bits) {
                _Alignas(16) char stack_tmp[16] = {0};
                char *tmp = f->type->size > 16 ? oc_alloc(f->type->size) : stack_tmp;
                read_bits(p, f, tmp, f->type);
                uint64_t fh = oc_hash(tmp, f->type);
                if (tmp != stack_tmp) oc_free(tmp);
                h = mix(h * 31 + fh);
            } else {
                OcAligned al; void *q = aligned_in(&al, (const char *)p + f->offset, f->type);
                h = mix(h * 31 + oc_hash(q, f->type));
                aligned_out(&al, NULL, f->type, 0);
            }
        }
        return h;
    }
    case K_ENUM: {
        int64_t tag = *(const int64_t *)p; uint64_t h = mix((uint64_t)tag + 19);
        if (tag >= 0 && tag < t->nvariants) {
            const OcVariant *v = &t->variants[tag];
            for (int64_t i = 0; i < v->nfields; i++) {
                OcAligned al; void *q = aligned_in(&al, (const char *)p + t->payloadOffset + v->fields[i].offset, v->fields[i].type);
                h = mix(h * 31 + oc_hash(q, v->fields[i].type));
                aligned_out(&al, NULL, v->fields[i].type, 0);
            }
        }
        return h;
    }
    case K_IFACE: { const OcAny *a = p; return oc_any_hash(a->t, a->data); }
    case K_MAP: return 23;
    }
    return 0;
}

static void read_bits(const void *base, const OcField *f, void *out, const OcType *t) {
    int64_t usz = f->unitSize > 0 ? f->unitSize : 8;
    if (usz > 8) usz = 8;
    uint64_t unit = load_u((const char *)base + f->offset, usz);
    uint64_t mask = f->bits >= 64 ? ~0ULL : (((uint64_t)1 << f->bits) - 1);
    uint64_t v = (unit >> f->bitOffset) & mask;
    if ((t->flags & F_SIGNED) && f->bits < 64 && ((v >> (f->bits - 1)) & 1)) v |= ~mask;
    memcpy(out, &v, (size_t)(t->size > 8 ? 8 : checked_i64_size(t->size)));
    if (t->size > 8) memset((char *)out + 8, (t->flags & F_SIGNED) && ((int64_t)v < 0) ? 0xff : 0, (size_t)(t->size - 8));
}

int64_t oc_equal(const void *a, const void *b, const OcType *t) {
    switch (t->kind) {
    case K_INT: {
        if (t->bits > 64) return wide_equal(t, a, t, b);
        uint64_t x = load_u(a, t->size), y = load_u(b, t->size);
        if (t->bits < 64) { uint64_t m = ((uint64_t)1 << t->bits) - 1; x &= m; y &= m; }
        return x == y;
    }
    case K_FLOAT:
        if (t->bits == 80 || t->bits == 128) return wide_equal_float(t, a, b);
        return oc_load_float(t, a) == oc_load_float(t, b);
    case K_BOOL: return (*(const unsigned char *)a & 1) == (*(const unsigned char *)b & 1);
    case K_STRING: return oc_str_eq(*(OcArr *const *)a, *(OcArr *const *)b);
    case K_PTR: return load_u(a, t->size) == load_u(b, t->size);
    case K_FUNC: { void *const *x = a, *const *y = b; return x[0] == y[0] && oc_env_id(x[1]) == oc_env_id(y[1]); }
    case K_DYN: {
        const OcArr *x = *(OcArr *const *)a, *y = *(OcArr *const *)b;
        int64_t n = alen(x);
        if (n != alen(y)) return 0;
        for (int64_t i = 0; i < n; i++) if (!oc_equal(x->data + i * t->elem->size, y->data + i * t->elem->size, t->elem)) return 0;
        return 1;
    }
    case K_ARRAY: {
        if (t->bits < 0) {
            a = *(void *const *)a; b = *(void *const *)b;
            if (!a || !b) return (a ? block_count(a, t->elem) : 0) == (b ? block_count(b, t->elem) : 0);
        }
        int64_t off = array_elems_offset(t->elem), n = block_count(a, t->elem);
        if (n != block_count(b, t->elem)) return 0;
        for (int64_t i = 0; i < n; i++) if (!oc_equal((const char *)a + off + i * t->elem->size, (const char *)b + off + i * t->elem->size, t->elem)) return 0;
        return 1;
    }
    case K_BUFFER:
        if (t->bits <= 0) return load_u(a, t->size) == load_u(b, t->size);
        for (int64_t i = 0; i < t->bits; i++) if (!oc_equal((const char *)a + i * t->elem->size, (const char *)b + i * t->elem->size, t->elem)) return 0;
        return 1;
    case K_STRUCT:
        if (t->flags & F_UNION) return memcmp(a, b, (size_t)t->size) == 0; /* fields overlap: compare the storage */
        for (int64_t i = 0; i < t->nfields; i++) {
            const OcField *f = &t->fields[i];
            if (f->bits) {
                _Alignas(16) char sx[16] = {0}; _Alignas(16) char sy[16] = {0};
                char *x = f->type->size > 16 ? oc_alloc(f->type->size) : sx;
                char *y = f->type->size > 16 ? oc_alloc(f->type->size) : sy;
                read_bits(a, f, x, f->type); read_bits(b, f, y, f->type);
                int64_t eq = oc_equal(x, y, f->type);
                if (x != sx) oc_free(x);
                if (y != sy) oc_free(y);
                if (!eq) return 0;
            } else {
                OcAligned la, lb;
                void *x = aligned_in(&la, (const char *)a + f->offset, f->type), *y = aligned_in(&lb, (const char *)b + f->offset, f->type);
                int64_t eq = oc_equal(x, y, f->type);
                aligned_out(&la, NULL, f->type, 0); aligned_out(&lb, NULL, f->type, 0);
                if (!eq) return 0;
            }
        }
        return 1;
    case K_ENUM: {
        int64_t ta = *(const int64_t *)a, tb = *(const int64_t *)b;
        if (ta != tb) return 0;
        if (ta < 0 || ta >= t->nvariants) return 1;
        const OcVariant *v = &t->variants[ta];
        for (int64_t i = 0; i < v->nfields; i++) {
            const OcField *f = &v->fields[i];
            OcAligned la, lb;
            void *x = aligned_in(&la, (const char *)a + t->payloadOffset + f->offset, f->type), *y = aligned_in(&lb, (const char *)b + t->payloadOffset + f->offset, f->type);
            int64_t eq = oc_equal(x, y, f->type);
            aligned_out(&la, NULL, f->type, 0); aligned_out(&lb, NULL, f->type, 0);
            if (!eq) return 0;
        }
        return 1;
    }
    case K_IFACE: { const OcAny *x = a, *y = b; return oc_any_equal(x->t, x->data, y->t, y->data); }
    case K_MAP: return oc_map_equal(*(OcMap *const *)a, *(OcMap *const *)b);
    }
    return 0;
}

int64_t oc_elems_equal(const char *a, int64_t na, const char *b, int64_t nb, const OcType *e) {
    if (na != nb) return 0;
    for (int64_t i = 0; i < na; i++) if (!oc_equal(a + i * e->size, b + i * e->size, e)) return 0;
    return 1;
}
int64_t oc_any_equal(const OcType *ta, const void *da, const OcType *tb, const void *db) {
    if (!ta || !tb) return ta == tb;
    if (is_number(ta) && is_number(tb) && !((ta->flags | tb->flags) & F_NAMED)) return numeric_equal(ta, da, tb, db);
    if (ta != tb) return 0;
    if (ta->kind == K_BUFFER && ta->bits <= 0) return da == db;
    if (ta->kind == K_ARRAY && ta->bits < 0) return oc_equal(&da, &db, ta);
    return oc_equal(da, db, ta);
}

/* ---------------- destruction ---------------- */
typedef struct {
    uint64_t k_lo;      /* inline 0..8 bytes (zero-padded), or (uintptr_t)OcArr* when ctrl == 0xFF */
    uint64_t val;       /* inline value (up to 8 bytes, !owned(vt)) */
} OcStr8Bucket;
struct OcMap {
    int64_t count, cap, tombs;
    const OcType *kt, *vt;
    uint8_t *ctrl;      /* 0 empty, 1 tombstone, 0x80|(h>>57) occupied */
    uint64_t *hashes;   /* 0 empty, 1 tombstone, else hash|2 */
    char *keys, *vals;
    uint64_t ver;
    uint8_t str_flat;   /* 1 when kt==K_STRING && !owned(vt) && vt->size<=8 && vt->align<=8 */
    uint8_t str8_only;  /* 1 when str_flat && all keys have len==8 && k_lo!=0 && tombs==0 */
};
typedef struct { const OcMap *m; uint64_t ver; int64_t idx; } OcMapCache;
static uint64_t oc_map_ver_gen;
static __thread OcMapCache oc_map_tls;
static void destroy_boxed(const OcType *t, void *data);
/* Release everything owned by the value stored at slot (slot itself stays). */
void oc_destroy(void *slot, const OcType *t) {
    if (!t || !owned(t)) return;
    switch (t->kind) {
    case K_STRING: {
        OcArr *a = *(OcArr **)slot;
        if (a && a->cap >= 0) oc_free(a);
        break;
    }
    case K_DYN: { OcArr *a = *(OcArr **)slot; oc_arr_free(&a, t->elem); break; }
    case K_MAP: {
        OcMap *m = *(OcMap **)slot;
        if (!m) break;
        if (m->str_flat) {
            OcStr8Bucket *bs = (OcStr8Bucket *)m->keys;
            uint8_t *ctrl = m->ctrl;
            for (int64_t i = 0; i < m->cap; i++) {
                if (ctrl[i] == 0xFF) {
                    OcArr *a = (OcArr *)(uintptr_t)bs[i].k_lo;
                    if (a && a->cap >= 0) oc_free(a);
                }
            }
            oc_free(m->ctrl); oc_free(m->keys); oc_free(m);
            break;
        }
        for (int64_t i = 0; i < m->cap; i++) {
            if (m->hashes[i] < 2) continue;
            oc_destroy(m->keys + i * m->kt->size, m->kt);
            oc_destroy(m->vals + i * m->vt->size, m->vt);
        }
        oc_free(m->ctrl); oc_free(m->hashes); oc_free(m->keys); oc_free(m->vals); oc_free(m);
        break;
    }
    case K_ARRAY: {
        char *blk = t->bits < 0 ? *(char **)slot : slot;
        if (!blk) break;
        int64_t off = array_elems_offset(t->elem), n = block_count(blk, t->elem);
        if (owned(t->elem)) for (int64_t i = 0; i < n; i++) oc_destroy(blk + off + i * t->elem->size, t->elem);
        if (t->bits < 0) oc_free(blk);
        break;
    }
    case K_BUFFER:
        if (t->bits > 0) for (int64_t i = 0; i < t->bits; i++) oc_destroy((char *)slot + i * t->elem->size, t->elem);
        break;
    case K_STRUCT:
        for (int64_t i = 0; i < t->nfields; i++) {
            const OcField *f = &t->fields[i];
            if (f->bits || !owned(f->type)) continue;
            OcAligned al; char *q = aligned_in(&al, (char *)slot + f->offset, f->type);
            oc_destroy(q, f->type);
            aligned_out(&al, (char *)slot + f->offset, f->type, 1);
        }
        break;
    case K_ENUM: {
        int64_t tag = *(int64_t *)slot;
        if (tag < 0 || tag >= t->nvariants) break;
        const OcVariant *v = &t->variants[tag];
        for (int64_t i = 0; i < v->nfields; i++) {
            if (!owned(v->fields[i].type)) continue;
            char *fp = (char *)slot + t->payloadOffset + v->fields[i].offset;
            OcAligned al; char *q = aligned_in(&al, fp, v->fields[i].type);
            oc_destroy(q, v->fields[i].type);
            aligned_out(&al, fp, v->fields[i].type, 1);
        }
        break;
    }
    case K_IFACE: { OcAny *x = slot; if (x->t) destroy_boxed(x->t, x->data); break; }
    case K_BUFLIST: oc_buf_drop((void **)slot); break;
    case K_CELLLIST: oc_cell_drop((void **)slot); break;
    case K_ENVPIN: { void *env = *(void **)slot; if (env) { *(void **)slot = NULL; oc_env_unpin(env); } break; }
    case K_FUNC: oc_env_release(((void **)slot)[1]); break;
    }
}
static void destroy_boxed(const OcType *t, void *data) {
    if (!data || (t->kind == K_BUFFER && t->bits <= 0)) return;
    if (t->kind == K_ARRAY && t->bits < 0) { oc_destroy(&data, t); return; }
    oc_destroy(data, t);
    oc_free(data);
}
/* Destroy then clear a slot (temporaries, reassignment, scope exit). */
void oc_drop(void *slot, const OcType *t) {
    oc_destroy(slot, t);
    memset(slot, 0, (size_t)t->size);
}
void oc_free_ptr(void *p, const OcType *pointee) {
    if (!p) return;
    if (pointee) oc_destroy(p, pointee);
    oc_free(p);
}
void oc_buf_push(void **head, void *blk, const OcType *elem) {
    if (!head || !blk) return;
    OcBufNode *n = xmalloc(sizeof(OcBufNode));
    n->blk = blk;
    n->elem = elem;
    n->next = (OcBufNode *)*head;
    *head = n;
}
void oc_buf_drop(void **head) {
    if (!head) return;
    OcBufNode *n = (OcBufNode *)*head;
    *head = NULL;
    while (n) {
        OcBufNode *next = n->next;
        if (n->blk) {
            if (n->elem && owned(n->elem)) {
                int64_t off = array_elems_offset(n->elem);
                int64_t cnt = block_count(n->blk, n->elem);
                for (int64_t i = 0; i < cnt; i++) {
                    oc_destroy((char *)n->blk + off + i * n->elem->size, n->elem);
                }
            }
            oc_free(n->blk);
        }
        free(n);
        n = next;
    }
}
const OcType oc_type_buflist = { K_BUFLIST, (int64_t)sizeof(void *), (int64_t)sizeof(void *), 0, F_OWNED, NULL, NULL, "<buflist>", 0, NULL, 0, NULL, 0, 0, NULL, NULL };

/* ---------------- closure environments ----------------
 * A function value is {code, env}. env points at an array of cell pointers,
 * one per captured variable, which closure bodies load directly; the header
 * sits just before it. A borrowed env (a closure kept local to its creating
 * function) points at that function's variables and owns only itself. An
 * owned env (an escaping copy) stores deep copies of the captured values
 * after the cell array, laid out as the capture tuple caps. id is the
 * identity shared by a closure and all of its copies (function equality). */
/* pin_state tracks active pinned calls and deferred release atomically, so
 * concurrent calls through one shared value (a global or *F heap closure) and
 * recursive calls may pin, unpin, and release it in any order: bit 0 is
 * ENV_DOOMED and bits 1..63 hold the active pin count stepped by ENV_PIN_STEP.
 * Pinning is not atomic with loading the value, so a store to a function
 * value must not race with a call through it: as for any shared variable,
 * such a store and call must be synchronized (threads README, sync). */
#define ENV_DOOMED   ((uint64_t)1)
#define ENV_PIN_STEP ((uint64_t)2)
typedef struct OcEnvHdr { const OcType *caps; uint64_t id; int64_t owned; _Atomic uint64_t pin_state; } OcEnvHdr;
/* Identities are never reused, unlike header addresses. */
static _Atomic uint64_t next_env_id = 1;
#define ENV_HDR(env) ((OcEnvHdr *)(env) - 1)
static size_t env_storage_offset(const OcType *caps) {
    size_t at = sizeof(OcEnvHdr) + (size_t)caps->nfields * sizeof(void *);
    size_t al = caps->align > 8 ? (size_t)caps->align : 8;
    return (at + al - 1) / al * al;
}
static void **env_alloc(const OcType *caps, int owned_env, uint64_t id) {
    size_t bytes = owned_env ? checked_add(env_storage_offset(caps), checked_i64_size(caps->size)) : sizeof(OcEnvHdr) + (size_t)caps->nfields * sizeof(void *);
    OcEnvHdr *h = oc_alloc_aligned_size(bytes, owned_env ? caps->align : 16);
    h->caps = caps; h->owned = owned_env;
    atomic_init(&h->pin_state, 0);
    h->id = id ? id : atomic_fetch_add_explicit(&next_env_id, 1, memory_order_relaxed);
    return (void **)(h + 1);
}
static void **env_borrow(const OcType *caps, void *const *cells, uint64_t id) {
    void **env = env_alloc(caps, 0, id);
    if (caps->nfields) memcpy(env, cells, (size_t)caps->nfields * sizeof(void *));
    return env;
}
/* Snapshots in progress on this thread: a closure that (transitively) captures
 * the closure being copied refers back to the new copy instead of recursing. */
typedef struct OcEnvCopy { struct OcEnvCopy *prev; const OcType *caps; void *const *src; void **dst; uint64_t id; } OcEnvCopy;
static __thread OcEnvCopy *env_copying;
static void *env_snapshot_cells(const OcType *caps, void *const *cells, uint64_t id) {
    size_t n = (size_t)caps->nfields;
    for (OcEnvCopy *e = env_copying; e; e = e->prev)
        if (id && e->id == id && e->caps == caps && !memcmp(e->src, cells, n * sizeof(void *))) return env_borrow(caps, e->dst, e->id);
    void **env = env_alloc(caps, 1, id);
    OcEnvHdr *h = ENV_HDR(env);
    char *storage = (char *)h + env_storage_offset(caps);
    for (size_t i = 0; i < n; i++) env[i] = storage + caps->fields[i].offset;
    OcEnvCopy e = { env_copying, caps, cells, env, h->id };
    env_copying = &e;
    for (size_t i = 0; i < n; i++) oc_copy(env[i], cells[i], caps->fields[i].type);
    env_copying = e.prev;
    return env;
}
/* oc_env_new creates the environment of an evaluated closure literal: cells
 * point at the captured variables; an escaping literal copies their values. */
void *oc_env_new(const OcType *caps, void *const *cells, int64_t owned_env) {
    return owned_env ? env_snapshot_cells(caps, cells, 0) : (void *)env_borrow(caps, cells, 0);
}
/* oc_env_snapshot is the escaping copy of a function value's environment. */
void *oc_env_snapshot(void *env) {
    if (!env) return NULL;
    OcEnvHdr *h = ENV_HDR(env);
    return env_snapshot_cells(h->caps, env, h->id);
}
static void env_free(OcEnvHdr *h) {
    if (h->owned) oc_destroy((char *)h + env_storage_offset(h->caps), h->caps);
    oc_free(h);
}
void oc_env_release(void *env) {
    if (!env) return;
    OcEnvHdr *h = ENV_HDR(env);
    uint64_t prev = atomic_fetch_or_explicit(&h->pin_state, ENV_DOOMED, memory_order_acq_rel);
    if (prev != 0) return;
    env_free(h);
}
uint64_t oc_env_id(void *env) { return env ? ENV_HDR(env)->id : 0; }
/* oc_env_pin holds env for a call that may overwrite the value it came from;
 * each call pairs its own pin increment with an oc_env_unpin decrement. */
int64_t oc_env_pin(void *env) {
    if (!env) return 0;
    atomic_fetch_add_explicit(&ENV_HDR(env)->pin_state, ENV_PIN_STEP, memory_order_relaxed);
    return 1;
}
void oc_env_unpin(void *env) {
    if (!env) return;
    OcEnvHdr *h = ENV_HDR(env);
    uint64_t prev = atomic_fetch_sub_explicit(&h->pin_state, ENV_PIN_STEP, memory_order_acq_rel);
    if (prev == (ENV_PIN_STEP | ENV_DOOMED)) env_free(h);
}
/* oc_func_share copies a function value that stays local to its function: a
 * borrowed environment keeps sharing the variables; an owned one is copied. */
void oc_func_share(void *dst, const void *src) {
    void **d = dst; void *const *s = src;
    d[0] = s[0];
    void *env = s[1];
    if (!env) { d[1] = NULL; return; }
    OcEnvHdr *h = ENV_HDR(env);
    d[1] = h->owned ? oc_env_snapshot(env) : (void *)env_borrow(h->caps, env, h->id);
}
/* oc_func_escape copies, in place, a function value about to be returned
 * from a named result if it still borrows the function's variables. */
void oc_func_escape(void *slot) {
    void **pair = slot;
    void *env = pair[1];
    if (!env || ENV_HDR(env)->owned) return;
    pair[1] = oc_env_snapshot(env);
    oc_env_release(env);
}
/* Captured locals live in heap cells released when their function returns. */
void oc_cell_push(void **head, void *cell, const OcType *t) {
    OcBufNode *n = xmalloc(sizeof(OcBufNode));
    n->blk = cell; n->elem = t; n->next = (OcBufNode *)*head;
    *head = n;
}
void oc_cell_drop(void **head) {
    if (!head) return;
    OcBufNode *n = (OcBufNode *)*head;
    *head = NULL;
    while (n) {
        OcBufNode *next = n->next;
        if (n->elem) oc_destroy(n->blk, n->elem);
        oc_free(n->blk);
        free(n);
        n = next;
    }
}
const OcType oc_type_celllist = { K_CELLLIST, (int64_t)sizeof(void *), (int64_t)sizeof(void *), 0, F_OWNED, NULL, NULL, "<celllist>", 0, NULL, 0, NULL, 0, 0, NULL, NULL };
/* An unwind slot holding an environment pinned by a call in progress: a panic
 * that unwinds through the call unpins it. */
const OcType oc_type_envpin = { K_ENVPIN, (int64_t)sizeof(void *), (int64_t)sizeof(void *), 0, F_OWNED, NULL, NULL, "<envpin>", 0, NULL, 0, NULL, 0, 0, NULL, NULL };
/* A function-typed named result to copy (oc_func_escape) before the frame's
 * locals are released, when the frame recovers a panic and returns it. */
const OcType oc_type_resultesc = { K_RESULTESC, (int64_t)(2 * sizeof(void *)), (int64_t)sizeof(void *), 0, 0, NULL, NULL, "<resultesc>", 0, NULL, 0, NULL, 0, 0, NULL, NULL };

void oc_data_destroy_elems(void *dst, int64_t count, const OcType *elem) {
    if (!dst || count <= 0 || !elem || !owned(elem)) return;
    size_t es = checked_i64_size(elem->size);
    for (int64_t i = 0; i < count; i++) {
        char *d = (char *)dst + (size_t)i * es;
        OcAligned al; void *q = aligned_in(&al, d, elem);
        oc_destroy(q, elem);
        aligned_out(&al, d, elem, 1);
    }
}
void oc_data_copy_elems(void *dst, const void *src, int64_t count, const OcType *elem) {
    if (count <= 0) return;
    if (!dst || !src) __builtin_trap();
    size_t es = checked_i64_size(elem->size);
    size_t bytes = checked_mul(checked_i64_size(count), es);
    if (!owned(elem)) {
        if (bytes) memmove(dst, src, bytes);
        return;
    }
    char *tmp = oc_alloc_aligned_size(bytes, elem->align);
    for (int64_t i = 0; i < count; i++) {
        OcAligned al; void *s = aligned_in(&al, (const char *)src + (size_t)i * es, elem);
        oc_copy(tmp + (size_t)i * es, s, elem);
        aligned_out(&al, NULL, elem, 0);
    }
    for (int64_t i = 0; i < count; i++) {
        char *d = (char *)dst + (size_t)i * es;
        OcAligned al; void *q = aligned_in(&al, d, elem);
        oc_destroy(q, elem);
        aligned_out(&al, NULL, elem, 0);
    }
    if (bytes) memcpy(dst, tmp, bytes);
    oc_free(tmp);
}

/* ---------------- boxing ---------------- */
void *oc_box(const OcType *t, const void *value) {
    int64_t size = t->size;
    /* Unsized buffer views box as their address: the view is non-owning. */
    if (t->kind == K_BUFFER && t->bits <= 0) { void *view; memcpy(&view, value, sizeof view); return view; }   /* may be a packed field */
    if (t->kind == K_ARRAY && t->bits < 0) return oc_block_copy(*(void *const *)value, t->elem);
    void *d = oc_alloc_aligned(size, t->align);
    oc_copy(d, value, t);
    return d;
}
/* Unbox into dst with ownership (deep copy). */
void oc_unbox(void *dst, const OcType *t, const void *data) { oc_copy(dst, data, t); }

/* ---------------- dynamic arrays ---------------- */
static void reserve_aligned_mode(OcArr **slot, int64_t need, int64_t es, int64_t align, int zero_tail) {
    OcArr *a = *slot;
    int64_t a_al = (a && a->cap >= 0) ? (int64_t)(a->data - (char *)a) : 0;
    if (a_al <= 24) a_al = 8;
    else if (a_al <= 32) a_al = 16;
    int64_t al = a_al > align ? a_al : align;
    if (!a) {
        int64_t cap = need < 8 ? 8 : need;
        *slot = zero_tail ? arr_make_aligned(0, cap, es, al) : arr_make_raw_aligned(0, cap, es, al);
        return;
    }
    if (need <= a->cap) return;
    int64_t cap = a->cap >= 4 ? (a->cap > INT64_MAX / 2 ? INT64_MAX : a->cap * 2) : 8;
    if (cap < need) cap = need;
    /* malloc/free only (no realloc): allocation tracking tools see every block. */
    OcArr *b = zero_tail ? arr_make_aligned(a->len, cap, es, al) : arr_make_raw_aligned(a->len, cap, es, al);
    if (a->len) memcpy(b->data, a->data, checked_mul(checked_i64_size(a->len), checked_i64_size(es)));
    if (a->cap >= 0) oc_free(a);
    *slot = b;
}
__attribute__((always_inline)) void oc_arr_reserve_plain(OcArr **slot, int64_t cap, int64_t es, int64_t align) {
    if (__builtin_expect(*slot == NULL && cap > 0, 1)) {
        *slot = arr_make_raw_aligned(0, cap, es, align);
    }
}
static void reserve_aligned(OcArr **slot, int64_t need, int64_t es, int64_t align) {
    reserve_aligned_mode(slot, need, es, align, 1);
}
/* Open a gap of 'count' elements at 'index'; returns its address. */
void *oc_arr_insert_aligned(OcArr **slot, int64_t index, int64_t count, int64_t es, int64_t align, int64_t site) {
    if (count < 0 || es < 0) __builtin_trap();
    int64_t len = alen(*slot);
    if (index < 0 || index > len) oc_bounds(index, len, site);
    int64_t total = checked_i64_add(len, count);
    reserve_aligned(slot, total, es, align);
    OcArr *a = *slot;
    size_t tail_bytes = checked_mul(checked_i64_size(len - index), checked_i64_size(es));
    if (tail_bytes) memmove(a->data + checked_i64_mul(index + count, es), a->data + checked_i64_mul(index, es), tail_bytes);
    a->len = total;
    return a->data + checked_i64_mul(index, es);
}
void *oc_arr_insert(OcArr **slot, int64_t index, int64_t count, int64_t es, int64_t site) {
    return oc_arr_insert_aligned(slot, index, count, es, 16, site);
}
void oc_arr_insert_from(OcArr **slot, int64_t index, const void *src, int64_t count, const OcType *elem, int64_t site) {
    if (count < 0) __builtin_trap();
    int64_t len = alen(*slot);
    if (index < 0 || index > len) oc_bounds(index, len, site);
    if (count == 0) return;
    int64_t es = elem->size;
    size_t bytes = checked_mul(checked_i64_size(count), checked_i64_size(es));
    if (bytes && !src) __builtin_trap();
    /* the source may alias the destination array: snapshot it first */
    char *copy = bytes ? oc_alloc_size(bytes) : NULL;
    if (bytes) memcpy(copy, src, bytes);
    char *dst = oc_arr_insert_aligned(slot, index, count, es, elem->align, site);
    if (bytes) memcpy(dst, copy, bytes);
    oc_free(copy);
    if (owned(elem)) for (int64_t i = 0; i < count; i++) oc_copy(dst + i * es, dst + i * es, elem);
}
__attribute__((always_inline)) void *oc_arr_push_aligned(OcArr **slot, int64_t es, int64_t align) {
    OcArr *a = *slot;
    if (__builtin_expect(a != NULL && a->len < a->cap, 1)) {
        int64_t len = a->len;
        a->len = len + 1;
        return a->data + (size_t)len * (size_t)es;
    }
    int64_t len = alen(a);
    reserve_aligned_mode(slot, checked_i64_add(len, 1), es, align, 0);
    a = *slot;
    a->len = len + 1;
    return a->data + checked_i64_mul(len, es);
}
__attribute__((always_inline)) void *oc_arr_push(OcArr **slot, int64_t es) {
    return oc_arr_push_aligned(slot, es, 16);
}
void oc_arr_remove(OcArr **slot, int64_t index, int64_t es, void *out, int64_t site) {
    OcArr *a = *slot; int64_t len = alen(a);
    if (index < 0 || index >= len) oc_bounds(index, len, site);
    size_t ses = checked_i64_size(es);
    if (ses) memcpy(out, a->data + checked_i64_mul(index, es), ses);
    size_t tail_bytes = checked_mul(checked_i64_size(len - index - 1), ses);
    if (tail_bytes) memmove(a->data + checked_i64_mul(index, es), a->data + checked_i64_mul(index + 1, es), tail_bytes);
    a->len = len - 1;
    if (ses) memset(a->data + checked_i64_mul(a->len, es), 0, ses);
}
__attribute__((always_inline)) void oc_arr_pop(OcArr **slot, int64_t es, void *out, int64_t site) {
    OcArr *a = *slot;
    int64_t len = alen(a);
    if (__builtin_expect(len == 0, 0)) oc_bounds(-1, 0, site);
    int64_t last = len - 1;
    a->len = last;
    size_t ses = (size_t)es;
    if (ses) {
        char *p = a->data + (size_t)last * ses;
        memcpy(out, p, ses);
        memset(p, 0, ses);
    }
}
__attribute__((always_inline)) void oc_arr_pop_plain(OcArr **slot, int64_t es, void *out, int64_t site) {
    OcArr *a = *slot;
    int64_t len = alen(a);
    if (__builtin_expect(len == 0, 0)) oc_bounds(-1, 0, site);
    int64_t last = len - 1;
    a->len = last;
    size_t ses = (size_t)es;
    if (ses) memcpy(out, a->data + (size_t)last * ses, ses);
}
OcArr *oc_arr_new_aligned(int64_t len, int64_t es, int64_t align, int64_t site) {
    if (len < 0) oc_negative_length(len, site);
    if (!len) return NULL;
    return arr_make_aligned(len, len, es, align);
}
OcArr *oc_arr_new(int64_t len, int64_t es, int64_t site) {
    return oc_arr_new_aligned(len, es, 16, site);
}
OcArr *oc_arr_from(const void *data, int64_t n, int64_t es) {
    if (n < 0) __builtin_trap();
    if (n == 0) return NULL;
    OcArr *a = arr_make(n, n, es);
    size_t bytes = checked_mul(checked_i64_size(n), checked_i64_size(es));
    if (bytes) {
        if (!data) __builtin_trap();
        memcpy(a->data, data, bytes);
    }
    return a;
}
/* New dynamic array of elements [lo, hi) from raw storage (deep copied). */
OcArr *oc_slice(const void *data, int64_t len, int64_t lo, int64_t hi, const OcType *elem, int64_t checked, int64_t site) {
    if (checked && (lo < 0 || hi > len || lo > hi)) oc_slice_bounds(lo, hi, len, site);
    if (!checked && (lo < 0 || lo > hi)) oc_slice_bounds(lo, hi, len, site);
    int64_t n = hi - lo;
    if (n <= 0) return NULL;
    int is_owned = owned(elem);
    OcArr *a = is_owned
        ? arr_make_aligned(n, n, elem->size, elem->align)
        : arr_make_raw_aligned(n, n, elem->size, elem->align);
    size_t bytes = checked_mul(checked_i64_size(n), checked_i64_size(elem->size));
    if (bytes) {
        if (!data) __builtin_trap();
        memcpy(a->data, (const char *)data + checked_i64_mul(lo, elem->size), bytes);
    }
    if (owned(elem)) for (int64_t i = 0; i < n; i++) oc_copy(a->data + i * elem->size, a->data + i * elem->size, elem);
    return a;
}
OcArr *oc_concat(const void *da, int64_t na, const void *db, int64_t nb, const OcType *elem) {
    if (na < 0 || nb < 0) __builtin_trap();
    int64_t n = checked_i64_add(na, nb), es = elem->size;
    if (n == 0) return NULL;
    OcArr *a = arr_make_aligned(n, n, es, elem->align);
    size_t ba = checked_mul(checked_i64_size(na), checked_i64_size(es));
    size_t bb = checked_mul(checked_i64_size(nb), checked_i64_size(es));
    if (ba) memcpy(a->data, da, ba);
    if (bb) memcpy(a->data + ba, db, bb);
    if (owned(elem)) for (int64_t i = 0; i < n; i++) oc_copy(a->data + i * es, a->data + i * es, elem);
    return a;
}
void oc_destroy(void *slot, const OcType *t);
void oc_arr_free(OcArr **slot, const OcType *elem) {
    OcArr *a = *slot;
    if (a && a->cap >= 0) {
        if (owned(elem)) {
            if (elem->kind == K_STRING || (elem->kind == K_DYN && !owned(elem->elem))) {
                OcArr **ps = (OcArr **)a->data;
                for (int64_t i = 0; i < a->len; i++) {
                    OcArr *sub = ps[i];
                    if (sub && sub->cap >= 0) oc_free(sub);
                }
            } else {
                for (int64_t i = 0; i < a->len; i++) oc_destroy(a->data + i * elem->size, elem);
            }
        }
        oc_free(a);
    }
    *slot = NULL;
}
__attribute__((always_inline)) void oc_str_free(OcArr *a) {
    if (a && a->cap >= 0) {
        if (__builtin_expect(oc_arr_reuse == NULL && a->cap >= 8 && a->cap <= 64 &&
                             (size_t)(a->data - (char *)a) <= 32 &&
                             alloc_stats_disabled(), 1)) {
            oc_arr_reuse = a;
            return;
        }
        oc_free(a);
    }
}
__attribute__((always_inline)) void oc_arr_free_plain(OcArr *a) {
    if (a && a->cap >= 0) oc_free(a);
}
/* Homogeneous interface arrays: elements [start, start+count) must share the
 * dynamic type of the rest of the array (or of the non-null elements). */
void oc_hom_range(OcArr *a, int64_t start, int64_t count) {
    int64_t n = alen(a);
    if (n < 2 || count <= 0 || start >= n) return;
    if (start < 0) {
        if (start <= -count) return;
        count += start;
        start = 0;
    }
    int64_t end = count > n - start ? n : start + count;
    OcAny *e = (OcAny *)a->data;
    const OcType *ref = NULL;
    for (int64_t i = start; i < end && !ref; i++) ref = e[i].t;
    if (!ref) return;
    for (int64_t i = start; i-- > 0;) {
        if (e[i].t && e[i].t != ref) __builtin_trap();
        if (e[i].t) break;
    }
    for (int64_t i = end; i < n; i++) {
        if (e[i].t && e[i].t != ref) __builtin_trap();
        if (e[i].t) break;
    }
    for (int64_t i = start; i < end; i++) {
        if (!e[i].t) continue;
        if (!ref) ref = e[i].t;
        else if (e[i].t != ref) __builtin_trap();
    }
}

/* Adjacent initialized slots make sequential writes cheap even when a long
 * prefix is null. Ignore the replaced slot when choosing the reference type. */
void oc_hom_store_check(OcArr *a, int64_t index, const OcType *type) {
    if (!type || alen(a) < 2) return;
    const OcAny *items = (const OcAny *)a->data;
    const OcType *ref = index > 0 ? items[index - 1].t : NULL;
    if (!ref && index < a->len - 1) ref = items[index + 1].t;
    for (int64_t i = 0; !ref && i < a->len; i++) {
        if (i != index) ref = items[i].t;
    }
    if (ref && ref != type) __builtin_trap();
}

/* Fixed-array block from a dynamic array (array() method). */
void *oc_arr_to_block(OcArr *a, const OcType *elem) {
    int64_t n = alen(a), off = array_elems_offset(elem);
    int64_t payload = checked_i64_mul(n, elem->size);
    char *r = oc_alloc_aligned(checked_i64_add(off, payload), elem->align);
    *(int64_t *)r = payload;
    if (payload) memcpy(r + off, a->data, (size_t)payload);
    if (owned(elem)) for (int64_t i = 0; i < n; i++) oc_copy(r + off + i * elem->size, r + off + i * elem->size, elem);
    return r;
}

/* ---------------- maps ---------------- */
/* Home bucket for a stored hash. Bit 1 is always set (key_hash), so the
 * index comes from the bits above it; otherwise only half the buckets
 * could ever be a key's starting point. */
static inline int bytes_eq_fast(const char *a, const char *b, int64_t n) {
    if (n == 8) {
        uint64_t x, y;
        memcpy(&x, a, 8);
        memcpy(&y, b, 8);
        return x == y;
    }
    if (n == 0) return 1;
    return memcmp(a, b, (size_t)n) == 0;
}
static inline uint8_t map_tag(uint64_t h) { return (uint8_t)(0x80U | ((h >> 57) & 0x7fU)); }
static inline int map_key_eq_fast(const OcMap *m, int64_t i, const void *key, const OcType *kt) {
    if (kt->kind == K_STRING) {
        const OcArr *ka = *(OcArr *const *)key;
        const OcArr *kb = ((OcArr *const *)m->keys)[i];
        if (ka == kb) return 1;
        int64_t la = alen(ka);
        return la == alen(kb) && (!la || bytes_eq_fast(ka->data, kb->data, la));
    }
    if (kt->kind == K_INT && kt->size == 8 && kt->bits == 64) {
        return ((const uint64_t *)m->keys)[i] == *(const uint64_t *)key;
    }
    return (int)oc_equal(m->keys + i * kt->size, key, kt);
}
/* Flat 16-byte string-key buckets: ctrl[i] is 0=empty, 1=tomb, 2..10=inline len 0..8, 0xFF=heap OcArr*. */
static __attribute__((always_inline)) uint64_t str_pack8(const OcArr *a, int64_t la) {
    if (la == 8) {
        uint64_t lo;
        memcpy(&lo, a->data, 8);
        return lo;
    }
    uint64_t lo = 0;
    if (la > 0) memcpy(&lo, a->data, (size_t)la);
    return lo;
}
static __attribute__((always_inline)) int str8_bucket_eq(uint8_t c, const OcStr8Bucket *b, const OcArr *ka, int64_t la, uint64_t k_lo) {
    if (la <= 8) return c == (uint8_t)(la + 2) && b->k_lo == k_lo;
    if (c != 0xFF) return 0;
    const OcArr *kb = (const OcArr *)(uintptr_t)b->k_lo;
    return ka == kb || (la == alen(kb) && bytes_eq_fast(ka->data, kb->data, la));
}
static uint64_t str8_bucket_hash(uint8_t c, const OcStr8Bucket *b) {
    if (c == 0xFF) {
        const OcArr *a = (const OcArr *)(uintptr_t)b->k_lo;
        return ((!a || !a->len) ? 3ULL : hash_bytes(a->data, a->len)) | 2ULL;
    }
    int64_t n = (int64_t)c - 2;
    if (n <= 0) return 3ULL;
    return hash_bytes(&b->k_lo, n) | 2ULL;
}
static OcArr *str8_bucket_materialize(uint8_t c, const OcStr8Bucket *b) {
    if (c == 0xFF) return oc_str_copy((OcArr *)(uintptr_t)b->k_lo);
    int64_t n = (int64_t)c - 2;
    if (n <= 0) return arr_make(0, 0, 1);
    return oc_str_bytes((const char *)&b->k_lo, n);
}
static OcArr *str8_bucket_view(uint8_t c, const OcStr8Bucket *b, OcArr *tmp_hdr, char tmp_buf[8]) {
    if (c == 0xFF) return (OcArr *)(uintptr_t)b->k_lo;
    int64_t n = (int64_t)c - 2;
    if (n <= 0) return NULL;
    memcpy(tmp_buf, &b->k_lo, 8);
    tmp_hdr->len = n;
    tmp_hdr->cap = -1;
    tmp_hdr->data = tmp_buf;
    return tmp_hdr;
}
static int64_t map_home(uint64_t h, int64_t cap) { return (int64_t)((h >> 2) & (uint64_t)(cap - 1)); }
static int64_t map_find_slot(const OcMap *m, const void *key, uint64_t h, int64_t *ins_slot) {
    if (!m || !m->cap) {
        if (ins_slot) *ins_slot = -1;
        return -1;
    }
    int64_t mask = m->cap - 1, i = map_home(h, m->cap);
    int64_t tomb = -1;
    if (m->str_flat) {
        const uint8_t *ctrl = m->ctrl;
        const OcStr8Bucket *bs = (const OcStr8Bucket *)m->keys;
        const OcArr *ka = *(OcArr *const *)key;
        int64_t la = alen(ka);
        uint64_t k_lo = la <= 8 ? str_pack8(ka, la) : 0;
        for (;;) {
            uint8_t c = ctrl[i];
            if (c == 0) {
                if (ins_slot) *ins_slot = tomb >= 0 ? tomb : i;
                return -1;
            }
            if (c == 1) {
                if (tomb < 0) tomb = i;
            } else if (str8_bucket_eq(c, &bs[i], ka, la, k_lo)) {
                return i;
            }
            i = (i + 1) & mask;
        }
    }
    const OcType *kt = m->kt;
    const uint8_t *ctrl = m->ctrl;
    uint8_t tag = map_tag(h);
    if (kt->kind == K_STRING) {
        OcArr *const *keys = (OcArr *const *)m->keys;
        const OcArr *ka = *(OcArr *const *)key;
        int64_t la = alen(ka);
        for (;;) {
            uint8_t c = ctrl[i];
            if (c == 0) {
                if (ins_slot) *ins_slot = tomb >= 0 ? tomb : i;
                return -1;
            }
            if (c == 1) {
                if (tomb < 0) tomb = i;
            } else if (c == tag) {
                const OcArr *kb = keys[i];
                if (ka == kb || (la == alen(kb) && (!la || bytes_eq_fast(ka->data, kb->data, la)))) return i;
            }
            i = (i + 1) & mask;
        }
    }
    if (kt->kind == K_INT && kt->size == 8 && kt->bits == 64) {
        const uint64_t *keys = (const uint64_t *)m->keys;
        uint64_t kv = *(const uint64_t *)key;
        for (;;) {
            uint8_t c = ctrl[i];
            if (c == 0) {
                if (ins_slot) *ins_slot = tomb >= 0 ? tomb : i;
                return -1;
            }
            if (c == 1) {
                if (tomb < 0) tomb = i;
            } else if (c == tag && keys[i] == kv) {
                return i;
            }
            i = (i + 1) & mask;
        }
    }
    int64_t ks = kt->size;
    const uint64_t *hashes = m->hashes;
    for (;;) {
        uint8_t c = ctrl[i];
        if (c == 0) {
            if (ins_slot) *ins_slot = tomb >= 0 ? tomb : i;
            return -1;
        }
        if (c == 1) {
            if (tomb < 0) tomb = i;
        } else if (c == tag && hashes[i] == h && oc_equal(m->keys + i * ks, key, kt)) {
            return i;
        }
        i = (i + 1) & mask;
    }
}
static int64_t map_find(const OcMap *m, const void *key, uint64_t h) {
    return map_find_slot(m, key, h, NULL);
}
static __attribute__((always_inline)) uint64_t key_hash(const OcType *kt, const void *key) {
    if (kt->kind == K_STRING) {
        const OcArr *a = *(OcArr *const *)key;
        return ((!a || !a->len) ? 3ULL : hash_bytes(a->data, a->len)) | 2ULL;
    }
    if (kt->kind == K_INT && kt->size == 8 && kt->bits == 64) {
        return mix(*(const uint64_t *)key) | 2ULL;
    }
    return oc_hash(key, kt) | 2ULL;
}
static void map_grow(OcMap *m) {
    int64_t old = m->cap;
    /* Rebuild in place only when clearing tombstones leaves room for churn. */
    int64_t cap = old ? ((m->count + 1) <= old / 4 ? old : checked_i64_mul(old, 2)) : 8;
    while ((m->count + 1) > cap / 2) cap = checked_i64_mul(cap, 2);
    m->cap = cap; m->tombs = 0;
    m->ver = __atomic_fetch_add(&oc_map_ver_gen, 1, __ATOMIC_RELAXED) + 1;
    if (m->str_flat) {
        uint8_t *oc = m->ctrl;
        OcStr8Bucket *ob = (OcStr8Bucket *)m->keys;
        uint8_t *nc = (uint8_t *)oc_alloc(cap);
        OcStr8Bucket *nb = (OcStr8Bucket *)oc_alloc_aligned(checked_i64_mul(cap, (int64_t)sizeof(OcStr8Bucket)), 16);
        m->ctrl = nc;
        m->keys = (char *)nb;
        int64_t mask = cap - 1;
        for (int64_t i = 0; i < old; i++) {
            uint8_t c = oc[i];
            if (c < 2) continue;
            uint64_t h = str8_bucket_hash(c, &ob[i]);
            int64_t j = map_home(h, cap);
            while (nc[j]) j = (j + 1) & mask;
            nc[j] = c;
            nb[j] = ob[i];
        }
        oc_free(oc); oc_free(ob);
        return;
    }
    uint8_t *oc = m->ctrl; uint64_t *oh = m->hashes; char *ok = m->keys, *ov = m->vals;
    int64_t ks = m->kt->size ? m->kt->size : 1;
    int64_t vs = m->vt->size ? m->vt->size : 1;
    m->ctrl = oc_alloc(cap);
    m->hashes = oc_alloc(checked_i64_mul(cap, 8));
    m->keys = oc_alloc_aligned(checked_i64_mul(cap, ks), m->kt ? m->kt->align : 16);
    m->vals = oc_alloc_aligned(checked_i64_mul(cap, vs), m->vt ? m->vt->align : 16);
    for (int64_t i = 0; i < old; i++) {
        if (oh[i] < 2) continue;
        int64_t j = map_home(oh[i], cap);
        while (m->ctrl[j]) j = (j + 1) & (cap - 1);
        m->ctrl[j] = map_tag(oh[i]);
        m->hashes[j] = oh[i];
        if (m->kt->size) memcpy(m->keys + j * m->kt->size, ok + i * m->kt->size, (size_t)m->kt->size);
        if (m->vt->size) memcpy(m->vals + j * m->vt->size, ov + i * m->vt->size, (size_t)m->vt->size);
    }
    oc_free(oc); oc_free(oh); oc_free(ok); oc_free(ov);
}
/* Returns the value slot for key, or NULL when absent. */
__attribute__((always_inline)) void *oc_map_get(OcMap *m, const void *key, const OcType *kt) {
    if (!m || !m->cap) return NULL;
    uint64_t h = key_hash(kt, key);
    if (m->str_flat) {
        int64_t mask = m->cap - 1;
        const uint8_t *ctrl = m->ctrl;
        const OcStr8Bucket *bs = (const OcStr8Bucket *)m->keys;
        const OcArr *ka = *(OcArr *const *)key;
        int64_t la = alen(ka);
        uint64_t k_lo = la <= 8 ? str_pack8(ka, la) : 0;
        int64_t i = map_home(h, m->cap);
        for (;;) {
            uint8_t c = ctrl[i];
            if (c == 0) return NULL;
            if (c >= 2 && str8_bucket_eq(c, &bs[i], ka, la, k_lo)) {
                oc_map_tls.m = m;
                oc_map_tls.ver = m->ver;
                oc_map_tls.idx = i;
                return (void *)&bs[i].val;
            }
            i = (i + 1) & mask;
        }
    }
    int64_t i;
    if (kt->kind == K_STRING) {
        int64_t mask = m->cap - 1;
        i = map_home(h, m->cap);
        const uint8_t *ctrl = m->ctrl;
        OcArr *const *keys = (OcArr *const *)m->keys;
        const OcArr *ka = *(OcArr *const *)key;
        int64_t la = alen(ka);
        uint8_t tag = map_tag(h);
        for (;;) {
            uint8_t c = ctrl[i];
            if (c == 0) return NULL;
            if (c == tag) {
                const OcArr *kb = keys[i];
                if (ka == kb || (la == alen(kb) && (!la || bytes_eq_fast(ka->data, kb->data, la)))) break;
            }
            i = (i + 1) & mask;
        }
    } else {
        i = map_find(m, key, h);
        if (i < 0) return NULL;
    }
    oc_map_tls.m = m;
    oc_map_tls.ver = m->ver;
    oc_map_tls.idx = i;
    return m->vals + i * m->vt->size;
}
/* Insert (or replace when replace != 0) and return the value slot directly. */
static __attribute__((noinline)) void *map_put_slow(OcMap **slot, const void *key, const void *val, const OcType *kt, const OcType *vt, int replace) {
    OcMap *m = *slot;
    if (!m) {
        m = oc_alloc(sizeof(OcMap));
        m->kt = kt; m->vt = vt;
        m->str_flat = (uint8_t)(kt->kind == K_STRING && !owned(vt) && vt->size <= 8 && vt->align <= 8);
        m->str8_only = m->str_flat;
        m->ver = __atomic_fetch_add(&oc_map_ver_gen, 1, __ATOMIC_RELAXED) + 1;
        *slot = m;
    }
    uint64_t h = key_hash(kt, key);
    int64_t j = -1;
    int64_t i = m->count ? map_find_slot(m, key, h, &j) : -1;
    if (m->str_flat) {
        if (i >= 0) {
            OcStr8Bucket *b = &((OcStr8Bucket *)m->keys)[i];
            char *old = (char *)&b->val;
            if (!replace) return old;
            if (vt->size && old != val) memmove(old, val, (size_t)vt->size);
            return old;
        }
        if (m->count + m->tombs >= m->cap / 2) {
            map_grow(m);
            j = map_home(h, m->cap);
            while (m->ctrl[j] >= 2) j = (j + 1) & (m->cap - 1);
        } else if (j < 0) {
            j = map_home(h, m->cap);
            while (m->ctrl[j] >= 2) j = (j + 1) & (m->cap - 1);
        }
        if (m->ctrl[j] == 1) m->tombs--;
        OcStr8Bucket *b = &((OcStr8Bucket *)m->keys)[j];
        const OcArr *ka = *(OcArr *const *)key;
        int64_t la = alen(ka);
        if (la <= 8) {
            uint64_t kl = str_pack8(ka, la);
            m->ctrl[j] = (uint8_t)(la + 2);
            b->k_lo = kl;
            if (la != 8 || kl == 0) m->str8_only = 0;
        } else {
            m->ctrl[j] = 0xFF;
            b->k_lo = (uint64_t)(uintptr_t)oc_str_copy((OcArr *)ka);
            m->str8_only = 0;
        }
        b->val = 0;
        if (val && vt->size) memcpy(&b->val, val, (size_t)vt->size);
        m->count++;
        return (void *)&b->val;
    }
    if (i >= 0) {
        char *old = m->vals + i * vt->size;
        if (!replace) return old;
        /* Replacement reuses the bucket; the copy is made before releasing the old value. */
        if (owned(vt)) {
            _Alignas(16) char stack_tmp[256];
            size_t vsz = vt->size ? checked_i64_size(vt->size) : 1;
            char *tmp = vsz <= sizeof(stack_tmp) && vt->align <= 16 ? stack_tmp : oc_alloc_aligned_size(vsz, vt->align);
            oc_copy(tmp, val, vt);
            oc_destroy(old, vt);
            if (vt->size) memcpy(old, tmp, (size_t)vt->size);
            if (tmp != stack_tmp) oc_free(tmp);
        } else if (vt->size && old != val) memmove(old, val, (size_t)vt->size);
        return old;
    }
    if (m->count + m->tombs >= m->cap / 2) {
        map_grow(m); /* at most half full */
        j = map_home(h, m->cap);
        while (m->ctrl[j] >= 0x80) j = (j + 1) & (m->cap - 1);
    } else if (j < 0) {
        j = map_home(h, m->cap);
        while (m->ctrl[j] >= 0x80) j = (j + 1) & (m->cap - 1);
    }
    if (m->ctrl[j] == 1) m->tombs--;
    m->ctrl[j] = map_tag(h);
    m->hashes[j] = h;
    oc_copy(m->keys + j * kt->size, key, kt);
    char *vslot = m->vals + j * vt->size;
    if (val) {
        if (owned(vt)) oc_copy(vslot, val, vt);
        else if (vt->size) memcpy(vslot, val, (size_t)vt->size);
    } else oc_zero(vslot, vt);
    m->count++;
    return vslot;
}
static __attribute__((always_inline)) void *map_put(OcMap **slot, const void *key, const void *val, const OcType *kt, const OcType *vt, int replace) {
    OcMap *m = *slot;
    if (__builtin_expect(m != NULL && m->count != 0 && oc_map_tls.m == m && oc_map_tls.ver == m->ver, 1)) {
        int64_t ci = oc_map_tls.idx;
        if (m->str_flat) {
            if (__builtin_expect(ci >= 0 && ci < m->cap, 1)) {
                uint8_t c = m->ctrl[ci];
                OcStr8Bucket *b = &((OcStr8Bucket *)m->keys)[ci];
                const OcArr *ka = *(OcArr *const *)key;
                int64_t la = alen(ka);
                uint64_t k_lo = la <= 8 ? str_pack8(ka, la) : 0;
                if (__builtin_expect(c >= 2 && str8_bucket_eq(c, b, ka, la, k_lo), 1)) {
                    char *old = (char *)&b->val;
                    if (!replace) return old;
                    if (vt->size && old != val) memmove(old, val, (size_t)vt->size);
                    return old;
                }
            }
        } else if (__builtin_expect(ci >= 0 && ci < m->cap && m->ctrl[ci] >= 0x80 && map_key_eq_fast(m, ci, key, kt), 1)) {
            char *old = m->vals + ci * vt->size;
            if (!replace) return old;
            if (!owned(vt)) {
                if (vt->size && old != val) memmove(old, val, (size_t)vt->size);
                return old;
            }
        }
    }
    return map_put_slow(slot, key, val, kt, vt, replace);
}
/* Insert or replace; key and value are copied deeply. */
__attribute__((always_inline)) void oc_map_set(OcMap **slot, const void *key, const void *val, const OcType *kt, const OcType *vt) {
    map_put(slot, key, val, kt, vt, 1);
}
/* Address of the value for key, inserting a zero value if missing (for m[k] op= v). */
__attribute__((always_inline)) void *oc_map_slot(OcMap **slot, const void *key, const OcType *kt, const OcType *vt) {
    return map_put(slot, key, NULL, kt, vt, 0);
}
static __attribute__((noinline)) void *map_entry_slow(OcMap **slot, const void *key, const OcType *kt, const OcType *vt, int64_t *found) {
    OcMap *m = *slot;
    int64_t before = m ? m->count : 0;
    void *p = map_put_slow(slot, key, NULL, kt, vt, 0);
    *found = (*slot)->count == before ? 1 : 0;
    return p;
}
/* Single-lookup upsert: returns value slot (inserting zero if absent) and sets *found. */
__attribute__((always_inline)) void *oc_map_entry(OcMap **slot, const void *key, const OcType *kt, const OcType *vt, int64_t *found) {
    OcMap *m = *slot;
    if (__builtin_expect(m != NULL && m->cap != 0 && m->str_flat, 1)) {
        const OcArr *ka = *(OcArr *const *)key;
        int64_t la = alen(ka);
        uint64_t h = ((!ka || !la) ? 3ULL : hash_bytes(ka->data, la)) | 2ULL;
        uint64_t k_lo = la <= 8 ? str_pack8(ka, la) : 0;
        int64_t mask = m->cap - 1;
        uint8_t *ctrl = m->ctrl;
        OcStr8Bucket *bs = (OcStr8Bucket *)m->keys;
        int64_t i = map_home(h, m->cap);
        int64_t tomb = -1;
        for (;;) {
            uint8_t c = ctrl[i];
            if (c == 0) {
                if (__builtin_expect(m->count + m->tombs < m->cap / 2, 1)) {
                    int64_t j = tomb >= 0 ? tomb : i;
                    if (tomb >= 0) m->tombs--;
                    OcStr8Bucket *ins = &bs[j];
                    if (la <= 8) {
                        ctrl[j] = (uint8_t)(la + 2);
                        ins->k_lo = k_lo;
                        if (la != 8 || k_lo == 0) m->str8_only = 0;
                    } else {
                        ctrl[j] = 0xFF;
                        ins->k_lo = (uint64_t)(uintptr_t)oc_str_copy((OcArr *)ka);
                        m->str8_only = 0;
                    }
                    ins->val = 0;
                    m->count++;
                    *found = 0;
                    return (void *)&ins->val;
                }
                return map_entry_slow(slot, key, kt, vt, found);
            }
            if (c == 1) {
                if (tomb < 0) tomb = i;
            } else if (str8_bucket_eq(c, &bs[i], ka, la, k_lo)) {
                *found = 1;
                return (void *)&bs[i].val;
            }
            i = (i + 1) & mask;
        }
    }
    return map_entry_slow(slot, key, kt, vt, found);
}
/* Direct-value lookup+insert for <=8-byte inline string keys (avoids OcArr header). */
__attribute__((always_inline)) void *oc_map_entry_str8(OcMap **slot, uint64_t k_lo, int64_t la, const OcType *kt, const OcType *vt, int64_t *found) {
    OcMap *m = *slot;
    if (__builtin_expect(m != NULL && m->cap != 0 && m->str_flat, 1)) {
        uint64_t h;
        if (la == 8) {
            uint64_t x = (k_lo ^ (k_lo >> 32)) * 11400714819323198485ULL;
            h = ((x >> 44) | (x << 20)) | 2ULL;
        } else {
            h = (la == 0 ? 3ULL : hash_bytes(&k_lo, la)) | 2ULL;
        }
        int64_t mask = m->cap - 1;
        OcStr8Bucket *bs = (OcStr8Bucket *)m->keys;
        int64_t i = map_home(h, m->cap);
        if (__builtin_expect(m->str8_only && la == 8 && k_lo != 0, 1)) {
            for (;;) {
                uint64_t bk = bs[i].k_lo;
                if (bk == k_lo) {
                    *found = 1;
                    return (void *)&bs[i].val;
                }
                if (bk == 0) {
                    if (__builtin_expect(m->count < m->cap / 2, 1)) {
                        m->ctrl[i] = 10;
                        bs[i].k_lo = k_lo;
                        bs[i].val = 0;
                        m->count++;
                        *found = 0;
                        return (void *)&bs[i].val;
                    }
                    break;
                }
                i = (i + 1) & mask;
            }
        } else {
            uint8_t tag = (uint8_t)(la + 2);
            uint8_t *ctrl = m->ctrl;
            int64_t tomb = -1;
            for (;;) {
                uint8_t c = ctrl[i];
                if (c == 0) {
                    if (__builtin_expect(m->count + m->tombs < m->cap / 2, 1)) {
                        int64_t j = tomb >= 0 ? tomb : i;
                        if (tomb >= 0) m->tombs--;
                        ctrl[j] = tag;
                        bs[j].k_lo = k_lo;
                        bs[j].val = 0;
                        if (la != 8 || k_lo == 0) m->str8_only = 0;
                        m->count++;
                        *found = 0;
                        return (void *)&bs[j].val;
                    }
                    break;
                }
                if (c == tag && bs[i].k_lo == k_lo) {
                    *found = 1;
                    return (void *)&bs[i].val;
                }
                if (c == 1 && tomb < 0) tomb = i;
                i = (i + 1) & mask;
            }
        }
    }
    OcArr tmp_hdr = { la, -1, (char *)&k_lo };
    OcArr *kp = la > 0 ? &tmp_hdr : NULL;
    return map_entry_slow(slot, &kp, kt, vt, found);
}
void oc_map_delete(OcMap **slot, const void *key, const OcType *kt) {
    OcMap *m = *slot;
    if (!m) return;
    int64_t i = map_find(m, key, key_hash(kt, key));
    if (i < 0) return;
    if (m->str_flat) {
        OcStr8Bucket *b = &((OcStr8Bucket *)m->keys)[i];
        if (m->ctrl[i] == 0xFF) {
            OcArr *a = (OcArr *)(uintptr_t)b->k_lo;
            if (a && a->cap >= 0) oc_free(a);
        }
        m->ctrl[i] = 1; b->k_lo = 0; b->val = 0;
        m->str8_only = 0;
        m->tombs++; m->count--;
        m->ver = __atomic_fetch_add(&oc_map_ver_gen, 1, __ATOMIC_RELAXED) + 1;
        return;
    }
    m->ctrl[i] = 1; m->hashes[i] = 1; m->tombs++; m->count--;
    m->ver = __atomic_fetch_add(&oc_map_ver_gen, 1, __ATOMIC_RELAXED) + 1;
    oc_destroy(m->keys + i * m->kt->size, m->kt);
    oc_destroy(m->vals + i * m->vt->size, m->vt);
    memset(m->keys + i * m->kt->size, 0, (size_t)m->kt->size);
    memset(m->vals + i * m->vt->size, 0, (size_t)m->vt->size);
}
int64_t oc_map_len(OcMap *m) { return m ? m->count : 0; }
OcMap *oc_map_copy(OcMap *m) {
    if (!m || !m->count) return NULL;
    OcMap *r = NULL;
    if (m->str_flat) {
        const uint8_t *ctrl = m->ctrl;
        const OcStr8Bucket *bs = (const OcStr8Bucket *)m->keys;
        for (int64_t i = 0; i < m->cap; i++) {
            if (ctrl[i] < 2) continue;
            OcArr tmp_hdr; char tmp_buf[8];
            OcArr *kv = str8_bucket_view(ctrl[i], &bs[i], &tmp_hdr, tmp_buf);
            oc_map_set(&r, &kv, &bs[i].val, m->kt, m->vt);
        }
        return r;
    }
    for (int64_t i = 0; i < m->cap; i++)
        if (m->hashes[i] >= 2) oc_map_set(&r, m->keys + i * m->kt->size, m->vals + i * m->vt->size, m->kt, m->vt);
    return r;
}
int64_t oc_map_equal(OcMap *a, OcMap *b) {
    if (oc_map_len(a) != oc_map_len(b)) return 0;
    if (!oc_map_len(a)) return 1;
    if (a->str_flat) {
        const uint8_t *ctrl = a->ctrl;
        const OcStr8Bucket *bs = (const OcStr8Bucket *)a->keys;
        for (int64_t i = 0; i < a->cap; i++) {
            if (ctrl[i] < 2) continue;
            OcArr tmp_hdr; char tmp_buf[8];
            OcArr *kv = str8_bucket_view(ctrl[i], &bs[i], &tmp_hdr, tmp_buf);
            void *v = oc_map_get(b, &kv, a->kt);
            if (!v || !oc_equal(&bs[i].val, v, a->vt)) return 0;
        }
        return 1;
    }
    for (int64_t i = 0; i < a->cap; i++) {
        if (a->hashes[i] < 2) continue;
        void *v = oc_map_get(b, a->keys + i * a->kt->size, a->kt);
        if (!v || !oc_equal(a->vals + i * a->vt->size, v, a->vt)) return 0;
    }
    return 1;
}
/* Snapshot for range: dynamic arrays of keys and values (deep copies). */
void oc_map_snapshot(OcMap *m, const OcType *kt, const OcType *vt, OcArr **keys, OcArr **vals) {
    if (keys) *keys = NULL;
    if (vals) *vals = NULL;
    if (!m || !m->count) return;
    if (keys) *keys = arr_make_aligned(m->count, m->count, kt->size, kt->align);
    if (vals) *vals = arr_make_aligned(m->count, m->count, vt->size ? vt->size : 1, vt->align);
    int64_t n = 0;
    if (m->str_flat) {
        const uint8_t *ctrl = m->ctrl;
        const OcStr8Bucket *bs = (const OcStr8Bucket *)m->keys;
        OcArr **kdst = keys ? (OcArr **)(*keys)->data : NULL;
        char *vdst = vals ? (*vals)->data : NULL;
        for (int64_t i = 0; i < m->cap; i++) {
            if (ctrl[i] < 2) continue;
            if (kdst) kdst[n] = str8_bucket_materialize(ctrl[i], &bs[i]);
            if (vdst && vt->size) memcpy(vdst + n * vt->size, &bs[i].val, (size_t)vt->size);
            n++;
        }
        return;
    }
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->hashes[i] < 2) continue;
        if (keys) oc_copy((*keys)->data + n * kt->size, m->keys + i * kt->size, kt);
        if (vals) oc_copy((*vals)->data + n * vt->size, m->vals + i * vt->size, vt);
        n++;
    }
}
/* contains(): whether any element is == to *val (Ocean equality). */
int64_t oc_arr_contains(OcArr *a, const void *val, const OcType *elem) {
    if (!a) return 0;
    for (int64_t i = 0; i < a->len; i++) if (oc_equal(a->data + i * elem->size, val, elem)) return 1;
    return 0;
}

/* keys()/values(): a dynamic array of deep copies of one side of the map. */
static OcArr *map_side(OcMap *m, const OcType *t, int64_t keys) {
    if (!m || !m->count) return NULL;
    int64_t sz = t->size ? t->size : 1;
    OcArr *a = arr_make_aligned(m->count, m->count, sz, t->align);
    int64_t n = 0;
    if (m->str_flat) {
        const uint8_t *ctrl = m->ctrl;
        const OcStr8Bucket *bs = (const OcStr8Bucket *)m->keys;
        for (int64_t i = 0; i < m->cap; i++) {
            if (ctrl[i] < 2) continue;
            if (keys) ((OcArr **)a->data)[n] = str8_bucket_materialize(ctrl[i], &bs[i]);
            else if (t->size) memcpy(a->data + n * sz, &bs[i].val, (size_t)t->size);
            n++;
        }
        return a;
    }
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->hashes[i] < 2) continue;
        oc_copy(a->data + n * sz, (keys ? m->keys : m->vals) + i * t->size, t);
        n++;
    }
    return a;
}
OcArr *oc_map_keys(OcMap *m, const OcType *kt) { return map_side(m, kt, 1); }
OcArr *oc_map_values(OcMap *m, const OcType *vt) { return map_side(m, vt, 0); }

/* ---------------- reflection ---------------- */
typedef struct { OcArr *name; OcAny value; } OcReflectFieldV1;
typedef struct { OcArr *name; OcAny value; uint8_t exported; } OcReflectFieldV2;
static void *field_block(int64_t n, size_t elem_size) {
    if (n < 0) __builtin_trap();
    int64_t payload = checked_i64_mul(n, (int64_t)elem_size);
    char *r = oc_alloc(checked_i64_add(8, payload));
    *(int64_t *)r = payload;
    return r;
}
void *oc_reflect_fields(const OcType *t, const void *data, int64_t with_exported) {
    size_t elem_size = with_exported ? sizeof(OcReflectFieldV2) : sizeof(OcReflectFieldV1);
    if (!t) return field_block(0, elem_size);
    if (t->kind == K_STRUCT) {
        char *blk = field_block(t->nfields, elem_size);
        char *base = blk + 8;
        for (int64_t i = 0; i < t->nfields; i++) {
            const OcField *f = &t->fields[i];
            OcReflectFieldV1 *slot = (OcReflectFieldV1 *)(base + (size_t)i * elem_size);
            slot->name = oc_str_c(f->name);
            slot->value.t = f->type;
            if (f->bits) {
                _Alignas(16) char stack_tmp[16] = {0};
                char *tmp = f->type->size > 16 ? oc_alloc(f->type->size) : stack_tmp;
                read_bits(data, f, tmp, f->type);
                slot->value.data = oc_box(f->type, tmp);
                if (tmp != stack_tmp) oc_free(tmp);
            }
            else if (f->type->kind == K_IFACE) {
                OcAligned al; void *q = aligned_in(&al, (const char *)data + f->offset, f->type);
                oc_copy(&slot->value, q, f->type);
                aligned_out(&al, NULL, f->type, 0);
            }
            else {
                OcAligned al; void *q = aligned_in(&al, (const char *)data + f->offset, f->type);
                slot->value.data = oc_box(f->type, q);
                aligned_out(&al, NULL, f->type, 0);
            }
            if (with_exported) ((OcReflectFieldV2 *)slot)->exported = f->exported ? 1 : 0;
        }
        return blk;
    }
    if (t->kind == K_ENUM) {
        int64_t tag = *(const int64_t *)data;
        if (tag < 0 || tag >= t->nvariants) return field_block(0, elem_size);
        const OcVariant *v = &t->variants[tag];
        char *blk = field_block(v->nfields, elem_size);
        char *base = blk + 8;
        for (int64_t i = 0; i < v->nfields; i++) {
            const OcField *f = &v->fields[i];
            OcReflectFieldV1 *slot = (OcReflectFieldV1 *)(base + (size_t)i * elem_size);
            slot->name = f->name && f->name[0] && !(f->name[0] >= '0' && f->name[0] <= '9') ? oc_str_c(f->name) : NULL;
            const char *p = (const char *)data + t->payloadOffset + f->offset;
            OcAligned al; void *q = aligned_in(&al, p, f->type);
            if (f->type->kind == K_IFACE) oc_copy(&slot->value, q, f->type);
            else { slot->value.t = f->type; slot->value.data = oc_box(f->type, q); }
            aligned_out(&al, NULL, f->type, 0);
            if (with_exported) ((OcReflectFieldV2 *)slot)->exported = 1;
        }
        return blk;
    }
    return field_block(0, elem_size);
}
int64_t oc_reflect_is_struct(const OcType *t) { return t && t->kind == K_STRUCT; }
int64_t oc_reflect_is_enum(const OcType *t) { return t && t->kind == K_ENUM; }
OcArr *oc_reflect_enum_variant(const OcType *t, const void *data) {
    if (!t || t->kind != K_ENUM) return NULL;
    int64_t tag = *(const int64_t *)data;
    if (tag < 0 || tag >= t->nvariants) return NULL;
    size_t a = strlen(t->name), b = strlen(t->variants[tag].name);
    char *s = xmalloc(checked_add(checked_add(a, b), 2));
    memcpy(s, t->name, a); s[a] = '.'; memcpy(s + a + 1, t->variants[tag].name, b); s[a + b + 1] = 0;
    OcArr *r = oc_str_c(s); free(s);
    return r;
}

/* Bytes of a boxed varint(n)/varuint(n) (also through a defined type): a header
 * byte holding the bit count of the top byte (+8 when signed), then the value's
 * little-endian bit pattern. Other values give an empty string. */
OcArr *oc_reflect_var_integer(const OcType *t, const void *data) {
    if (!t || t->kind != K_INT || !(t->flags & F_VARW) || !data) return arr_make(0, 0, 1);
    int64_t bits = t->bits, bytes = (bits + 7) / 8;
    OcArr *r = arr_make(bytes + 1, bytes + 1, 1);
    int64_t top = (bits - 1) % 8 + 1;
    r->data[0] = (char)(top + ((t->flags & F_SIGNED) ? 8 : 0));
    memcpy(r->data + 1, data, (size_t)bytes);
    if (top < 8) r->data[bytes] &= (char)((1 << top) - 1); /* drop padding bits */
    return r;
}

/* Elements of a boxed array as a dynamic array of boxes (mixed []any). */
OcArr *oc_box_elements(const OcType *t, const void *data) {
    const char *elems; int64_t n; const OcType *e = t->elem;
    if (t->kind == K_DYN) { if (!data) return NULL; const OcArr *a = *(OcArr *const *)data; n = alen(a); elems = a ? a->data : NULL; }
    else if (t->kind == K_ARRAY) { if (!data) return NULL; n = block_count(data, e); elems = (const char *)data + array_elems_offset(e); }
    else return NULL;
    if (!n) return NULL;
    OcArr *r = arr_make(n, n, sizeof(OcAny));
    OcAny *out = (OcAny *)r->data;
    for (int64_t i = 0; i < n; i++) {
        if (e->kind == K_IFACE) oc_copy(&out[i], elems + i * e->size, e);
        else { out[i].t = e; out[i].data = oc_box(e, elems + i * e->size); }
    }
    return r;
}
/* Element-wise conformance of a boxed array value: every element's dynamic
 * type passes m (when given) and, for homogeneous targets, all are the same. */
typedef _Bool (*OcMatcher)(const OcType *);
static int elems_match(const OcType *et, const char *elems, int64_t n, OcMatcher m, int64_t hom) {
    const OcType *first = NULL;
    for (int64_t i = 0; i < n; i++) {
        const OcType *dt = et->kind == K_IFACE ? ((const OcAny *)(elems + i * et->size))->t : et;
        if (!dt) continue;
        if (m && !m(dt)) return 0;
        if (hom && first && dt != first) return 0;
        if (!first) first = dt;
    }
    return 1;
}
_Bool oc_elems_match(const OcType *t, const void *data, OcMatcher m, int64_t hom) {
    if (!t) return 0;
    if (t->kind == K_DYN) { const OcArr *a = *(OcArr *const *)data; return elems_match(t->elem, a ? a->data : NULL, alen(a), m, hom); }
    if (t->kind == K_ARRAY) {
        const char *blk = data; /* a boxed runtime-sized array's data is its block */
        if (!blk) return 1;
        return elems_match(t->elem, blk + array_elems_offset(t->elem), block_count(blk, t->elem), m, hom);
    }
    return 0;
}
/* Converting an interface array: trap unless every element conforms. */
void oc_iface_elems_check(OcArr *a, OcMatcher m, int64_t hom) {
    if (!elems_match(&(OcType){.kind = K_IFACE, .size = sizeof(OcAny)}, a ? a->data : NULL, alen(a), m, hom)) __builtin_trap();
}

/* Fixed-array block of boxes for array<any>. */
void *oc_box_elements_block(const OcType *t, const void *data) {
    OcArr *a = oc_box_elements(t, data);
    int64_t n = alen(a);
    int64_t payload = checked_i64_mul(n, (int64_t)sizeof(OcAny));
    char *r = oc_alloc(checked_i64_add(8, payload));
    *(int64_t *)r = payload;
    if (n) memcpy(r + 8, a->data, (size_t)payload);
    if (a) oc_free(a); /* elements were moved into the block */
    return r;
}

/* ---------------- interface dispatch ---------------- */
typedef struct { const OcType *t; const char *name; void *fn; } OcGenericMethod;
/* defined by every generated module */
extern const int64_t oc_generic_method_count;
extern const OcGenericMethod oc_generic_methods[];
void *oc_method(const OcType *t, const char *name, int64_t site) {
    if (t) {
        for (int64_t i = 0; i < oc_generic_method_count; i++)
            if (oc_generic_methods[i].t == t && !strcmp(oc_generic_methods[i].name, name)) return oc_generic_methods[i].fn;
    }
    if (!t) {
        OcArr *msg = oc_str_c("method call on null interface");
        oc_panic(msg, site);
    }
    for (int64_t i = 0; i < t->nmethods; i++) if (t->methods[i].name == name) return t->methods[i].fn;
    for (int64_t i = 0; i < t->nmethods; i++) if (!strcmp(t->methods[i].name, name)) return t->methods[i].fn;
    __builtin_trap();
}

/* ---------------- panics, defers, recover ---------------- */
typedef struct OcPanic {
    struct OcPanic *outer;
    OcArr *msg;
    char *header;
    size_t header_length;
    OcFrame *deferFrame;
    int recovered, active, returnPanic;
} OcPanic;
static __thread OcPanic *panicking;
static __thread int thread_returning;
static __thread jmp_buf thread_return_jb;
static __thread OcFrame *thread_return_next;
static __thread OcFrame *thread_return_cur;

static int is_strict_ancestor(const OcFrame *anc, const OcFrame *f) {
    if (!anc || !f) return 0;
    for (const OcFrame *c = f->prev; c; c = c->prev) if (c == anc) return 1;
    return 0;
}

static void clear_panics_for_frame(OcFrame *f, int all) {
    extern const OcType oc_type_string;
    while (panicking && (all || !is_strict_ancestor(panicking->deferFrame, f))) {
        OcPanic *old = panicking;
        panicking = old->outer;
        if (old->msg) oc_drop(&old->msg, &oc_type_string);
        free(old->header);
        old->header = NULL;
        old->active = 0;
    }
}

static void release_defer(OcDefer *d) {
    d->thunk(d, 0);
    oc_free(d);
}

void oc_run_defers(OcFrame *f) {
    f->site &= ~FORWARD_BIT;
    while (f->defers) {
        OcDefer *d = f->defers;
        f->defers = d->next;
        d->next = f->active_defers;
        f->active_defers = d;
        oc_in_defer++;
        d->thunk(d, 1);
        oc_in_defer--;
        f->active_defers = d->next;
        release_defer(d);
    }
}

void oc_func_escape(void *slot);
/* returning: the frame will still return its named results (a recovered
 * panic), so function-typed ones are copied first; otherwise the frame is
 * abandoned and their environments are released. */
static void drop_locals(OcFrame *f, int returning) {
    if (!f->locals) return;
    const OcLocal *l = f->locals;
    while (l->t) l++;
    while (l != f->locals) {
        l--;
        if (l->t->kind == K_RESULTESC) {
            if (!l->slot) continue;
            if (returning) oc_func_escape(l->slot);
            else { void **pair = l->slot; void *env = pair[1]; pair[1] = NULL; oc_env_release(env); }
            continue;
        }
        if (l->slot) oc_drop(l->slot, l->t);
    }
}
static void discard_defers(OcFrame *f) {
    while (f->defers) {
        OcDefer *d = f->defers;
        f->defers = d->next;
        release_defer(d);
    }
}
/* Called only when unwinding has reached the frame that invoked the defer.
 * A panic recovered inside the deferred call leaves its active record intact. */
static void abandon_active_defers(OcFrame *f) {
    while (f->active_defers) {
        OcDefer *d = f->active_defers;
        f->active_defers = d->next;
        oc_in_defer--;
        release_defer(d);
    }
}

extern void ocean_threads_panic_exit(int32_t status); /* threads.c or a module stub */
static void die(void) {
    if (ocean_threads_panic_exit) ocean_threads_panic_exit(1);
    exit(1);
}

static char *msg_text(OcArr *msg, size_t *length) {
    int64_t n = alen(msg);
    char *s = xmalloc(checked_add(checked_i64_size(n), 8));
    memcpy(s, "Panic: ", 7);
    if (n) memcpy(s + 7, msg->data, (size_t)n);
    s[7 + n] = 0;
    *length = (size_t)n + 7;
    return s;
}

/* Unwind from frame 'start', running defers; recovery resumes in the frame. */
void oc_drop(void *slot, const OcType *t);
/* Locals only need releasing when some outer frame may recover (otherwise the
 * process is about to exit). */
static int recovery_possible(OcFrame *f) {
    for (; f; f = f->prev) if (f->jb) return 1;
    return 0;
}
static void unwind(OcArr *msg, int64_t site, OcFrame *start, OcFrame *traceFrom, int64_t traceSite) {
    OcPanic p = {0};
    p.header = msg_text(msg, &p.header_length);
    p.outer = panicking; p.msg = msg; p.deferFrame = start; p.active = 1;
    panicking = &p;
    for (OcFrame *f = start; f; f = f->prev) {
        oc_top = f;
        int on_return_chain = 0;
        if (thread_returning && (f == thread_return_cur || is_strict_ancestor(f, thread_return_cur))) {
            on_return_chain = 1;
            thread_return_cur = f;
            thread_return_next = f->prev;
        }
        abandon_active_defers(f);
        if (f->defers) {
            p.deferFrame = f;
            oc_run_defers(f);
            if (p.recovered && (on_return_chain || f->jb)) {
                clear_panics_for_frame(f, 0);
                discard_defers(f);
                if (on_return_chain) {
                    drop_locals(f, 0);
                    oc_in_defer = f->in_defer;
                    oc_top = f;
                    thread_return_next = f->prev;
                    longjmp(thread_return_jb, 1);
                }
                drop_locals(f, 1);
                oc_in_defer = f->in_defer;
                oc_top = f;
                _longjmp(*(jmp_buf *)f->jb, 1);
            }
        }
        /* the panic continues past this frame: release what it owns */
        if (f->locals && (p.recovered || thread_returning || recovery_possible(f->prev))) drop_locals(f, 0);
    }
    oc_trace(p.header, p.header_length, site, traceFrom, traceSite);
    die();
}
void oc_panic(OcArr *msg, int64_t site) {
    OcFrame *f = oc_top;
    unwind(msg, site, f, f, site);
}
_Noreturn void oc_panic_sync_closed(void) {
    oc_panic(oc_str_c("synchronization object is closed"), oc_top ? oc_top->site : 0);
    abort();
}
void oc_panic_div_zero(int64_t site) { oc_panic(oc_str_c("integer division by zero"), site); }
void oc_panic_neg_shift(int64_t site) { oc_panic(oc_str_c("negative shift count"), site); }
/* return panic: attribute to the caller's call site; skip this function's
 * defers and those of forwarding callers. */
void oc_return_panic(OcArr *msg, int64_t site) {
    OcFrame *f = oc_top;
    OcFrame *target = f && f->prev ? f->prev : f;
    if (!f || !f->prev || !f->prev->name) { unwind(msg, site, f, f, site); return; }
    while (target->prev && target->prev->name && (target->site & FORWARD_BIT)) target = target->prev;
    int can_rec = recovery_possible(target);
    for (OcFrame *s = f; s && s != target; s = s->prev) {
        if (thread_returning && (s == thread_return_cur || is_strict_ancestor(s, thread_return_cur))) {
            thread_return_cur = s->prev;
            thread_return_next = s->prev ? s->prev->prev : NULL;
        }
        abandon_active_defers(s);
        discard_defers(s);
        if (can_rec || thread_returning) drop_locals(s, 0);
    }
    unwind(msg, target->site & ~FORWARD_BIT, target, f, site);
}
void oc_recover(OcAny *out) {
    out->t = NULL; out->data = NULL;
    OcPanic *p = panicking;
    if (!p || !p->active || p->recovered) return;
    if (!oc_top || oc_top->prev != p->deferFrame) return;
    p->recovered = 1;
    extern const OcType oc_type_string;
    out->t = &oc_type_string;
    OcArr **box = oc_alloc(8);
    *box = oc_str_copy(p->msg); /* the panic keeps (and later frees) its own */
    out->data = box;
}
int64_t oc_can_cancel(void) { return !oc_in_defer; }
void oc_uninit_func(int64_t site) { oc_panic(oc_str_c("call of an uninitialized function"), site); }
void oc_map_missing(int64_t site) { oc_panic(oc_str_c("map key does not exist"), site); }

/* Thread return/cancel: run every defer on this thread, then exit it. */
extern _Noreturn void ocean_threads_exit(void);
extern void ocean_threads_begin_return(void);
void ocean_runtime_thread_return(void) {
    if (ocean_threads_begin_return) ocean_threads_begin_return();
    clear_panics_for_frame(NULL, 1);
    thread_returning = 1;
    thread_return_cur = NULL;
    thread_return_next = oc_top;
    if (setjmp(thread_return_jb)) {
        /* Resumed after a defer panic unwind; continue with thread_return_next. */
    }
    while (thread_return_next) {
        OcFrame *f = thread_return_next;
        thread_return_cur = f;
        thread_return_next = f->prev;
        oc_top = f;
        abandon_active_defers(f);
        oc_run_defers(f);
        drop_locals(f, 0);
    }
    thread_returning = 0;
    thread_return_cur = NULL;
    thread_return_next = NULL;
    oc_in_defer = 0;
    oc_top = NULL;
    if (ocean_threads_exit) ocean_threads_exit();
    exit(0);
}
int ocean_runtime_can_cancel(void) { return !oc_in_defer; }
void ocean_runtime_closure_init(void) {}
void ocean_runtime_thread_invoke(void *code, void *environment) {
    oc_top = NULL;
    ((void (*)(void *))code)(environment);
}

/* ---------------- startup ---------------- */
/* os.Args lock. A library can publish the host arguments from its load-time
 * constructor after an earlier extern func call already started Ocean code
 * on other threads (SPEC §11.9), so os.setArgs and os.Args take this lock
 * around publishing and copying the arguments. It lives in core, not the
 * threads runtime, so programs using os stay free of threads (and build for
 * WebAssembly); the critical sections are a pointer swap and one copy. */
static int32_t oc_args_spin;
void ocean_args_lock(void) {
    while (__atomic_exchange_n(&oc_args_spin, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&oc_args_spin, __ATOMIC_RELAXED)) {}
    }
}
void ocean_args_unlock(void) { __atomic_store_n(&oc_args_spin, 0, __ATOMIC_RELEASE); }
extern void oc_init_globals(void);
extern void oc_set_args(char *stream, int64_t argc);
/* oc_pass_args hands argv to os.Args as one stream of NUL-terminated strings. */
static void oc_pass_args(int argc, char **argv) {
    size_t total = 0;
    for (int i = 0; i < argc; i++) total = checked_add(total, checked_add(strlen(argv[i] ? argv[i] : ""), 1));
    char *stream = xmalloc(checked_add(total, 1)), *p = stream;
    for (int i = 0; i < argc; i++) {
        const char *s = argv[i] ? argv[i] : "";
        size_t n = strlen(s) + 1;
        memcpy(p, s, n);
        p += n;
    }
    *p = 0;
    oc_set_args(stream, argc);
    free(stream);
}
#ifndef OC_LIBRARY
extern int64_t oc_user_main(void);
int oc_argc; char **oc_argv;
int oc_start(void) {
    int argc = oc_argc; char **argv = oc_argv;
    if (!argv || argc <= 0) { static char *none[] = {"", NULL}; argv = none; argc = 1; }
    oc_pass_args(argc, argv);
    oc_init_globals();
    int64_t status = oc_user_main();
    return (int)status;
}
#else
static int32_t oc_lib_args_set;
static void oc_pass_lib_args(int argc, char **argv) {
    if (argc > 0 && argv) {
        oc_pass_args(argc, argv);
        __atomic_store_n(&oc_lib_args_set, 1, __ATOMIC_RELEASE);
    }
}
/* glibc passes argc and argv to constructors. For early calls and other
 * platforms, obtain the host arguments before initializing globals. */
#if defined(__APPLE__)
#include <crt_externs.h>
#elif defined(__linux__)
#include <errno.h>
#include <fcntl.h>
/* oc_proc_args reads /proc/self/cmdline when argv is unavailable. */
static void oc_proc_args(void) {
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    size_t len = 0, cap = 4096;
    char *buf = xmalloc(cap);
    for (;;) {
        if (len == cap) {
            cap = checked_add(cap, cap);
            char *grown = realloc(buf, cap);
            if (!grown) { free(buf); close(fd); return; }
            buf = grown;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    int argc = 0;
    for (size_t i = 0; i < len; i++) if (buf[i] == 0) argc++;
    char **argv = xmalloc(checked_add((size_t)argc, 1) * sizeof(char *));
    size_t at = 0;
    for (int i = 0; i < argc; i++) { argv[i] = buf + at; at += strlen(buf + at) + 1; }
    oc_pass_lib_args(argc, argv);
    free(argv);
    free(buf);
}
#endif
static void oc_library_args(int argc, char **argv) {
#if defined(__APPLE__)
    (void)argc; (void)argv;
    oc_pass_lib_args(*_NSGetArgc(), *_NSGetArgv());
#elif defined(_WIN32)
    (void)argc; (void)argv;
    oc_pass_lib_args(__argc, __argv);
#elif defined(__linux__) && defined(__GLIBC__)
    if (argc > 0 && argv) oc_pass_lib_args(argc, argv);
    else oc_proc_args();
#elif defined(__linux__)
    (void)argc; (void)argv;
    oc_proc_args();
#else
    (void)argc; (void)argv;
#endif
}

/* Library initialization (SPEC §11.9). A library runs package initialization
 * once: from its load-time constructor, or from the first extern func C calls
 * before that constructor ran (a C constructor that runs first). Every extern
 * func checks oc_lib_state (2 once initialized) with an acquire load first;
 * oc_lib_ensure runs init exactly once and aborts if another thread enters
 * before initialization finishes, while the initializing thread itself may
 * call extern funcs during init. */
int32_t oc_lib_state; /* 0 not started, 1 running, 2 done */
static __thread int oc_lib_initializing;
static void oc_lib_ensure_args(void (*init)(void), int argc, char **argv) {
    int32_t state = __atomic_load_n(&oc_lib_state, __ATOMIC_ACQUIRE);
    if (state != 2) {
        if (oc_lib_initializing) return;
        int32_t expected = 0;
        if (__atomic_compare_exchange_n(&oc_lib_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            oc_lib_initializing = 1;
            oc_library_args(argc, argv);
            init();
            oc_lib_initializing = 0;
            __atomic_store_n(&oc_lib_state, 2, __ATOMIC_RELEASE);
            return;
        }
        if (expected != 2) {
            fprintf(stderr, "Fatal: extern func called from another thread during library initialization\n");
            die();
        }
    }
#if defined(__linux__) && defined(__GLIBC__)
    if (argc > 0 && argv && !__atomic_load_n(&oc_lib_args_set, __ATOMIC_ACQUIRE)) {
        int32_t exp = 0;
        if (__atomic_compare_exchange_n(&oc_lib_args_set, &exp, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            oc_pass_args(argc, argv);
    }
#else
    (void)argc; (void)argv;
#endif
}

void oc_lib_ensure(void (*init)(void)) {
    oc_lib_ensure_args(init, 0, NULL);
}

#if defined(__linux__) && defined(__GLIBC__)
void oc_library_start(int argc, char **argv, char **envp) {
    (void)envp;
    oc_lib_ensure_args(oc_init_globals, argc, argv);
}
#else
void oc_library_start(void) {
    oc_lib_ensure(oc_init_globals);
}
#endif
#endif
