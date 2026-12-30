/* gc.c — conservative mark-and-sweep garbage collector, global interpreter
 * lock and thread registry.
 *
 * All interpreter objects are allocated with gc_alloc(). Roots are the C
 * stacks of every registered thread (scanned conservatively, including the
 * registers saved by setjmp), explicitly registered memory ranges and pinned
 * objects. Object bodies are scanned conservatively unless allocated atomic.
 * Only the thread holding the GIL allocates or collects; threads that are
 * blocked (GIL released) record their stack extent when they release it. */
#include "waka.h"

typedef struct GcHdr {
    size_t size;
    uint32_t flags;
    uint32_t fin;
} GcHdr;

enum { GF_MARK = 1, GF_ATOMIC = 2, GF_PINNED = 4 };

struct WThread {
    void *stack_base;
    void *stack_top;     /* recorded when the GIL is released */
    jmp_buf regs;
    int has_gil;
    int alive;
    WThread *next;
};

static GcHdr **objs;
static size_t nobjs, capobjs, nsorted;
static size_t heap_bytes, bytes_since, threshold = 32u << 20;
static size_t mem_limit;
volatile int gc_over_limit;
static uintptr_t heap_lo = (uintptr_t)-1, heap_hi;
static size_t stress_every, stress_count;

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define NO_ASAN __attribute__((no_sanitize_address))
#  endif
#endif
#if !defined(NO_ASAN) && defined(__SANITIZE_ADDRESS__)
#  define NO_ASAN __attribute__((no_sanitize_address))
#endif
#ifndef NO_ASAN
#  define NO_ASAN
#endif

typedef struct Root { char *start; size_t len; } Root;
static Root *roots;
static size_t nroots, caproots;

static GcHdr **mstack;
static size_t msp, mcap;

static plat_mutex reg_lock;
static WThread *threads;
static PLAT_TLS WThread *cur_thread;

static plat_mutex gil_m;
static plat_cond gil_c, gil_sw;
static int gil_held;
volatile int gil_waiters;
static uint64_t gil_switches;

void gc_init(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    plat_mutex_init(&reg_lock);
    plat_mutex_init(&gil_m);
    plat_cond_init(&gil_c);
    plat_cond_init(&gil_sw);
    {
        const char *st = getenv("WAKA_GC_STRESS");
        if (st && atoi(st) > 0) stress_every = (size_t)atoi(st);
    }
}

size_t gc_heap_bytes(void) { return heap_bytes; }
void gc_set_limit(size_t bytes) { mem_limit = bytes; }

void *gc_alloc_fin(size_t size, int atomic, int fin) {
    GcHdr *h;
    uintptr_t lo, hi;
    if (bytes_since > threshold || (stress_every && ++stress_count % stress_every == 0)) gc_collect();
    h = (GcHdr *)calloc(1, sizeof(GcHdr) + (size ? size : 1));
    if (!h) {
        gc_collect();
        h = (GcHdr *)calloc(1, sizeof(GcHdr) + (size ? size : 1));
        if (!h) { fprintf(stderr, "waka: out of memory\n"); exit(70); }
    }
    h->size = size;
    h->flags = atomic ? GF_ATOMIC : 0;
    h->fin = (uint32_t)fin;
    if (nobjs == capobjs) {
        capobjs = capobjs ? capobjs * 2 : 4096;
        objs = (GcHdr **)realloc(objs, sizeof(GcHdr *) * capobjs);
    }
    objs[nobjs++] = h;
    heap_bytes += size + sizeof(GcHdr);
    bytes_since += size + sizeof(GcHdr);
    lo = (uintptr_t)(h + 1);
    hi = lo + size;
    if (lo < heap_lo) heap_lo = lo;
    if (hi > heap_hi) heap_hi = hi;
    if (mem_limit && heap_bytes > mem_limit && bytes_since > (mem_limit >> 4)) {
        gc_collect();
        if (heap_bytes > mem_limit) gc_over_limit = 1;
    }
    return h + 1;
}

void *gc_alloc(size_t size, int atomic) { return gc_alloc_fin(size, atomic, FIN_NONE); }

void *gc_realloc(void *p, size_t newsize, int atomic) {
    GcHdr *h;
    void *n;
    if (!p) return gc_alloc(newsize, atomic);
    h = (GcHdr *)p - 1;
    if (newsize <= h->size) return p;
    n = gc_alloc(newsize, atomic);
    memcpy(n, p, h->size);
    return n;
}

void gc_pin(void *p) { if (p) ((GcHdr *)p - 1)->flags |= GF_PINNED; }
void gc_unpin(void *p) { if (p) ((GcHdr *)p - 1)->flags &= ~(uint32_t)GF_PINNED; }

void gc_add_root(void *start, size_t len) {
    if (nroots == caproots) {
        caproots = caproots ? caproots * 2 : 64;
        roots = (Root *)realloc(roots, sizeof(Root) * caproots);
    }
    roots[nroots].start = (char *)start;
    roots[nroots].len = len;
    nroots++;
}

void gc_remove_root(void *start) {
    size_t i;
    for (i = 0; i < nroots; i++) {
        if (roots[i].start == (char *)start) {
            roots[i] = roots[--nroots];
            return;
        }
    }
}

/* ── lookup ── */
static GcHdr *find_obj(uintptr_t p) {
    size_t lo = 0, hi = nobjs;
    GcHdr *h;
    uintptr_t s;
    if (p < heap_lo || p > heap_hi) return NULL;
    while (lo < hi) {
        size_t mid = (lo + hi) >> 1;
        if ((uintptr_t)(objs[mid] + 1) <= p) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return NULL;
    h = objs[lo - 1];
    s = (uintptr_t)(h + 1);
    if (p >= s && p <= s + h->size) return h;
    return NULL;
}

static void mark_hdr(GcHdr *h) {
    if (h->flags & GF_MARK) return;
    h->flags |= GF_MARK;
    if (h->flags & GF_ATOMIC) return;
    if (msp == mcap) {
        mcap = mcap ? mcap * 2 : 4096;
        mstack = (GcHdr **)realloc(mstack, sizeof(GcHdr *) * mcap);
    }
    mstack[msp++] = h;
}

NO_ASAN static void scan_range(const void *start, const void *end) {
    uintptr_t a = ((uintptr_t)start + sizeof(void *) - 1) & ~(uintptr_t)(sizeof(void *) - 1);
    uintptr_t e = (uintptr_t)end;
    for (; a + sizeof(void *) <= e; a += sizeof(void *)) {
        uintptr_t p = *(const uintptr_t *)a;
        if (p >= heap_lo && p <= heap_hi) {
            GcHdr *h = find_obj(p);
            if (h) mark_hdr(h);
        }
    }
}

static void drain(void) {
    while (msp) {
        GcHdr *h = mstack[--msp];
        scan_range(h + 1, (char *)(h + 1) + h->size);
    }
}

static int cmp_ptr(const void *a, const void *b) {
    uintptr_t x = (uintptr_t) * (GcHdr *const *)a, y = (uintptr_t) * (GcHdr *const *)b;
    return x < y ? -1 : x > y;
}

static void sort_objs(void) {
    if (nsorted == nobjs) return;
    qsort(objs + nsorted, nobjs - nsorted, sizeof(GcHdr *), cmp_ptr);
    if (nsorted > 0) {
        /* merge the two sorted runs */
        GcHdr **tmp = (GcHdr **)malloc(sizeof(GcHdr *) * nobjs);
        size_t i = 0, j = nsorted, k = 0;
        while (i < nsorted && j < nobjs) tmp[k++] = ((uintptr_t)objs[i] < (uintptr_t)objs[j]) ? objs[i++] : objs[j++];
        while (i < nsorted) tmp[k++] = objs[i++];
        while (j < nobjs) tmp[k++] = objs[j++];
        memcpy(objs, tmp, sizeof(GcHdr *) * nobjs);
        free(tmp);
    }
    nsorted = nobjs;
}

static void finalize(GcHdr *h) {
    void *p = h + 1;
    switch (h->fin) {
    case FIN_CHAN: {
        Chan *c = (Chan *)p;
        plat_mutex_destroy(&c->m);
        plat_cond_destroy(&c->c);
        break;
    }
    case FIN_NATIVE: {
        Native *n = (Native *)p;
        if (n->type && n->type->finalize && n->ptr) n->type->finalize(n->ptr);
        n->ptr = NULL;
        break;
    }
    default: break;
    }
}

NO_ASAN static PLAT_NOINLINE void scan_current_stack(WThread *self) {
    jmp_buf jb;
    void *top;
    setjmp(jb);
    top = plat_alloc_stack_hint();
    scan_range(&jb, (char *)&jb + sizeof jb);
    if (self && self->stack_base) scan_range(top, self->stack_base);
}

void gc_collect(void) {
    size_t i, j;
    WThread *t;
    size_t live = 0;
    if (!nobjs) return;
    sort_objs();
    heap_lo = (uintptr_t)(objs[0] + 1);
    heap_hi = 0;
    for (i = 0; i < nobjs; i++) {
        uintptr_t e = (uintptr_t)(objs[i] + 1) + objs[i]->size;
        if (e > heap_hi) heap_hi = e;
    }
    /* roots */
    for (i = 0; i < nobjs; i++) if (objs[i]->flags & GF_PINNED) mark_hdr(objs[i]);
    for (i = 0; i < nroots; i++) scan_range(roots[i].start, roots[i].start + roots[i].len);
    plat_mutex_lock(&reg_lock);
    for (t = threads; t; t = t->next) {
        if (!t->alive) continue;
        if (t == cur_thread) continue;
        if (t->stack_top && t->stack_base) {
            scan_range(&t->regs, (char *)&t->regs + sizeof t->regs);
            scan_range(t->stack_top, t->stack_base);
        }
    }
    plat_mutex_unlock(&reg_lock);
    scan_current_stack(cur_thread);
    drain();
    /* sweep */
    for (i = 0, j = 0; i < nobjs; i++) {
        GcHdr *h = objs[i];
        if (h->flags & (GF_MARK | GF_PINNED)) {
            h->flags &= ~(uint32_t)GF_MARK;
            objs[j++] = h;
            live += h->size + sizeof(GcHdr);
        } else {
            if (h->fin) finalize(h);
            free(h);
        }
    }
    nobjs = nsorted = j;
    heap_bytes = live;
    bytes_since = 0;
    threshold = live < (16u << 20) ? (16u << 20) : live;
    if (mem_limit && threshold > mem_limit / 4) threshold = mem_limit / 4 > (1u << 20) ? mem_limit / 4 : (1u << 20);
    if (mstack && mcap > 65536) { free(mstack); mstack = NULL; mcap = 0; }
}

/* ── threads ── */
WThread *thread_register(void *stack_base) {
    WThread *t = (WThread *)calloc(1, sizeof(WThread));
    t->stack_base = stack_base;
    t->alive = 1;
    plat_mutex_lock(&reg_lock);
    t->next = threads;
    threads = t;
    plat_mutex_unlock(&reg_lock);
    cur_thread = t;
    return t;
}

void thread_unregister(WThread *t) {
    WThread **pp;
    plat_mutex_lock(&reg_lock);
    for (pp = &threads; *pp; pp = &(*pp)->next) {
        if (*pp == t) { *pp = t->next; break; }
    }
    plat_mutex_unlock(&reg_lock);
    if (cur_thread == t) cur_thread = NULL;
    free(t);
}

WThread *thread_current(void) { return cur_thread; }

void gil_acquire(WThread *t) {
    plat_mutex_lock(&gil_m);
    gil_waiters++;
    while (gil_held) plat_cond_wait(&gil_c, &gil_m);
    gil_waiters--;
    gil_held = 1;
    gil_switches++;
    plat_cond_broadcast(&gil_sw);
    plat_mutex_unlock(&gil_m);
    if (t) { t->has_gil = 1; t->stack_top = NULL; }
    cur_thread = t;
}

PLAT_NOINLINE void gil_release(WThread *t) {
    if (t) {
        setjmp(t->regs);
        t->stack_top = plat_alloc_stack_hint();
        t->has_gil = 0;
    }
    plat_mutex_lock(&gil_m);
    gil_held = 0;
    plat_cond_signal(&gil_c);
    plat_mutex_unlock(&gil_m);
}

PLAT_NOINLINE void gil_yield(WThread *t) {
    uint64_t s;
    if (!gil_waiters) return;
    if (t) {
        setjmp(t->regs);
        t->stack_top = plat_alloc_stack_hint();
        t->has_gil = 0;
    }
    plat_mutex_lock(&gil_m);
    s = gil_switches;
    gil_held = 0;
    plat_cond_signal(&gil_c);
    while (gil_switches == s && gil_waiters > 0) {
        if (plat_cond_timedwait(&gil_sw, &gil_m, 0.05)) break;
    }
    gil_waiters++;
    while (gil_held) plat_cond_wait(&gil_c, &gil_m);
    gil_waiters--;
    gil_held = 1;
    gil_switches++;
    plat_cond_broadcast(&gil_sw);
    plat_mutex_unlock(&gil_m);
    if (t) { t->has_gil = 1; t->stack_top = NULL; }
    cur_thread = t;
}
