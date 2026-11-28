// libxbmem.dylib: heap accounting for the memory runs (`run_all.py --windowed --memory`).
//
// Loaded with DYLD_INSERT_LIBRARIES, it interposes every malloc-family entry point (the plain,
// zone and typed `malloc_type_*` ones) and counts the usable size (`malloc_size`) of each block
// as it is allocated and freed:
//
// - per process: live heap bytes, their peak, and bytes/blocks allocated since launch;
// - per thread: bytes this thread allocated and freed, so a phase timed on one thread is charged
//   only for its own allocations, not for what another thread does meanwhile (a render thread,
//   an engine thread, a decoder).
//
// Harnesses look up `xb_mem_read` with dlsym(RTLD_DEFAULT) and read the counters at the same
// points they read their phase timers. Nothing is counted in normal (timing) runs: the library
// is not loaded there. `phys_footprint` (task_info) covers what the heap counters cannot see:
// GPU buffers and textures (IOAccelerator memory is charged to the process on Apple silicon),
// IOSurfaces, mmap'd arenas and runtime-managed heaps.
//
// Anonymous private mmap/munmap calls are counted too, apart from the heap (`xb_mem_mapped`):
// some runtimes give large blocks pages of their own (Silk's system allocator maps every block of
// 256 KiB or more). libmalloc takes its own pages with mach_vm_allocate, so nothing is counted
// twice. A munmap is charged only for ranges an anonymous mmap counted.

#include <malloc/malloc.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <sys/mman.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned long long malloc_type_id_t_;

void *malloc_type_malloc(size_t, malloc_type_id_t_);
void *malloc_type_calloc(size_t, size_t, malloc_type_id_t_);
void malloc_type_free(void *, malloc_type_id_t_);
void *malloc_type_realloc(void *, size_t, malloc_type_id_t_);
void *malloc_type_valloc(size_t, malloc_type_id_t_);
void *malloc_type_aligned_alloc(size_t, size_t, malloc_type_id_t_);
int malloc_type_posix_memalign(void **, size_t, size_t, malloc_type_id_t_);
void *malloc_type_zone_malloc(malloc_zone_t *, size_t, malloc_type_id_t_);
void *malloc_type_zone_calloc(malloc_zone_t *, size_t, size_t, malloc_type_id_t_);
void malloc_type_zone_free(malloc_zone_t *, void *, malloc_type_id_t_);
void *malloc_type_zone_realloc(malloc_zone_t *, void *, size_t, malloc_type_id_t_);
void *malloc_type_zone_valloc(malloc_zone_t *, size_t, malloc_type_id_t_);
void *malloc_type_zone_memalign(malloc_zone_t *, size_t, size_t, malloc_type_id_t_);

typedef struct {
    int64_t live;            // heap bytes in use (process)
    int64_t peak;            // highest `live` since launch or the last xb_mem_reset_peak
    uint64_t allocated;      // bytes allocated since launch (process)
    uint64_t blocks;         // blocks allocated since launch (process)
    uint64_t footprint;      // phys_footprint: what Activity Monitor's Memory column shows
    uint64_t footprint_peak; // its peak since launch (the kernel's ledger)
    uint64_t t_allocated;    // bytes this thread allocated since it started
    uint64_t t_freed;        // bytes this thread freed since it started
    uint64_t t_blocks;       // blocks this thread allocated
} xb_mem;

static _Atomic int64_t g_live;
static _Atomic int64_t g_peak;
static _Atomic uint64_t g_allocated;
static _Atomic uint64_t g_blocks;
static _Atomic int64_t g_mapped_live;
static _Atomic uint64_t g_mapped_total;
static _Atomic int64_t g_peak_all; // highest heap + mapped live

static inline void peak_all(void) {
    int64_t all = atomic_load_explicit(&g_live, memory_order_relaxed) + atomic_load_explicit(&g_mapped_live, memory_order_relaxed);
    int64_t peak = atomic_load_explicit(&g_peak_all, memory_order_relaxed);
    while (all > peak &&
           !atomic_compare_exchange_weak_explicit(&g_peak_all, &peak, all, memory_order_relaxed, memory_order_relaxed)) {
    }
}

typedef struct {
    uint64_t allocated, freed, blocks;
    uint64_t mapped, unmapped;
    uint32_t depth; // interposers on this thread's stack: only the outermost counts
} thread_counts;

static pthread_key_t g_key;
static _Atomic int g_ready;

static void thread_done(void *t) { free(t); } // the real free: calls inside this image are not interposed

__attribute__((constructor)) static void init(void) {
    pthread_key_create(&g_key, thread_done);
    atomic_store(&g_ready, 1);
}

static inline thread_counts *me(void) {
    if (!atomic_load_explicit(&g_ready, memory_order_relaxed)) return NULL;
    thread_counts *t = pthread_getspecific(g_key);
    if (!t) {
        t = calloc(1, sizeof *t);
        if (t) pthread_setspecific(g_key, t);
    }
    return t;
}

static inline void on_alloc(void *p) {
    if (!p) return;
    size_t n = malloc_size(p);
    int64_t live = atomic_fetch_add_explicit(&g_live, (int64_t)n, memory_order_relaxed) + (int64_t)n;
    atomic_fetch_add_explicit(&g_allocated, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_blocks, 1, memory_order_relaxed);
    int64_t peak = atomic_load_explicit(&g_peak, memory_order_relaxed);
    while (live > peak &&
           !atomic_compare_exchange_weak_explicit(&g_peak, &peak, live, memory_order_relaxed, memory_order_relaxed)) {
    }
    peak_all();
    thread_counts *t = me();
    if (t) {
        t->allocated += n;
        t->blocks += 1;
    }
}

static inline size_t before_free(void *p) { return p ? malloc_size(p) : 0; }

static inline void on_free(size_t n) {
    if (!n) return;
    atomic_fetch_sub_explicit(&g_live, (int64_t)n, memory_order_relaxed);
    thread_counts *t = me();
    if (t) t->freed += n;
}

// ---- the interposers -------------------------------------------------------------------------
//
// libmalloc's exported entry points call each other through their own stubs (malloc_zone_malloc
// → malloc_type_zone_malloc, …), and interposing applies to those calls too, so one allocation
// can pass through two interposers. Each interposer enters/leaves a per-thread depth and only
// the outermost one counts.

static inline thread_counts *enter(void) {
    thread_counts *t = me();
    if (t) t->depth++;
    return t;
}
static inline int outer(thread_counts *t) { return !t || --t->depth == 0; }

static void *x_malloc(size_t n) { thread_counts *t = enter(); void *p = malloc(n); if (outer(t)) on_alloc(p); return p; }
static void *x_calloc(size_t c, size_t n) { thread_counts *t = enter(); void *p = calloc(c, n); if (outer(t)) on_alloc(p); return p; }
static void *x_valloc(size_t n) { thread_counts *t = enter(); void *p = valloc(n); if (outer(t)) on_alloc(p); return p; }
static void *x_aligned_alloc(size_t a, size_t n) { thread_counts *t = enter(); void *p = aligned_alloc(a, n); if (outer(t)) on_alloc(p); return p; }
static int x_posix_memalign(void **out, size_t a, size_t n) {
    thread_counts *t = enter();
    int r = posix_memalign(out, a, n);
    if (outer(t) && r == 0) on_alloc(*out);
    return r;
}
static void x_free(void *p) { thread_counts *t = enter(); size_t n = before_free(p); free(p); if (outer(t)) on_free(n); }
static void *x_realloc(void *p, size_t n) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = realloc(p, n);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); }
    return r;
}

static void *x_zone_malloc(malloc_zone_t *z, size_t n) { thread_counts *t = enter(); void *p = malloc_zone_malloc(z, n); if (outer(t)) on_alloc(p); return p; }
static void *x_zone_calloc(malloc_zone_t *z, size_t c, size_t n) { thread_counts *t = enter(); void *p = malloc_zone_calloc(z, c, n); if (outer(t)) on_alloc(p); return p; }
static void *x_zone_valloc(malloc_zone_t *z, size_t n) { thread_counts *t = enter(); void *p = malloc_zone_valloc(z, n); if (outer(t)) on_alloc(p); return p; }
static void *x_zone_memalign(malloc_zone_t *z, size_t a, size_t n) { thread_counts *t = enter(); void *p = malloc_zone_memalign(z, a, n); if (outer(t)) on_alloc(p); return p; }
static void x_zone_free(malloc_zone_t *z, void *p) { thread_counts *t = enter(); size_t n = before_free(p); malloc_zone_free(z, p); if (outer(t)) on_free(n); }
static void *x_zone_realloc(malloc_zone_t *z, void *p, size_t n) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = malloc_zone_realloc(z, p, n);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); }
    return r;
}

static void *x_t_malloc(size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_malloc(n, id); if (outer(t)) on_alloc(p); return p; }
static void *x_t_calloc(size_t c, size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_calloc(c, n, id); if (outer(t)) on_alloc(p); return p; }
static void *x_t_valloc(size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_valloc(n, id); if (outer(t)) on_alloc(p); return p; }
static void *x_t_aligned_alloc(size_t a, size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_aligned_alloc(a, n, id); if (outer(t)) on_alloc(p); return p; }
static int x_t_posix_memalign(void **out, size_t a, size_t n, malloc_type_id_t_ id) {
    thread_counts *t = enter();
    int r = malloc_type_posix_memalign(out, a, n, id);
    if (outer(t) && r == 0) on_alloc(*out);
    return r;
}
static void x_t_free(void *p, malloc_type_id_t_ id) { thread_counts *t = enter(); size_t n = before_free(p); malloc_type_free(p, id); if (outer(t)) on_free(n); }
static void *x_t_realloc(void *p, size_t n, malloc_type_id_t_ id) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = malloc_type_realloc(p, n, id);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); }
    return r;
}
static void *x_tz_malloc(malloc_zone_t *z, size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_zone_malloc(z, n, id); if (outer(t)) on_alloc(p); return p; }
static void *x_tz_calloc(malloc_zone_t *z, size_t c, size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_zone_calloc(z, c, n, id); if (outer(t)) on_alloc(p); return p; }
static void *x_tz_valloc(malloc_zone_t *z, size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_zone_valloc(z, n, id); if (outer(t)) on_alloc(p); return p; }
static void *x_tz_memalign(malloc_zone_t *z, size_t a, size_t n, malloc_type_id_t_ id) { thread_counts *t = enter(); void *p = malloc_type_zone_memalign(z, a, n, id); if (outer(t)) on_alloc(p); return p; }
static void x_tz_free(malloc_zone_t *z, void *p, malloc_type_id_t_ id) { thread_counts *t = enter(); size_t n = before_free(p); malloc_type_zone_free(z, p, id); if (outer(t)) on_free(n); }
static void *x_tz_realloc(malloc_zone_t *z, void *p, size_t n, malloc_type_id_t_ id) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = malloc_type_zone_realloc(z, p, n, id);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); }
    return r;
}

// Entry points libmalloc implements on top of its own realloc/free (intra-image calls, which
// interposing realloc/free does not see), and the batch and options variants.
void *reallocf(void *, size_t);
void *x_reallocarray_orig(void *, size_t, size_t) __asm("_reallocarray$DARWIN_EXTSN");
void *x_reallocarrayf_orig(void *, size_t, size_t) __asm("_reallocarrayf$DARWIN_EXTSN");
void *malloc_zone_malloc_with_options_np(malloc_zone_t *, size_t, size_t, unsigned long long);
void *malloc_type_zone_malloc_with_options(malloc_zone_t *, size_t, size_t, malloc_type_id_t_, unsigned long long);

static void *x_reallocf(void *p, size_t n) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = reallocf(p, n);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); } else if (o && (n)) on_free(old); // reallocf frees on failure
    return r;
}
static void *x_reallocarray(void *p, size_t c, size_t n) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = x_reallocarray_orig(p, c, n);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); }
    return r;
}
static void *x_reallocarrayf(void *p, size_t c, size_t n) {
    thread_counts *t = enter();
    size_t old = before_free(p);
    void *r = x_reallocarrayf_orig(p, c, n);
    int o = outer(t);
    if (o && r) { on_free(old); on_alloc(r); } else if (o && (c && n)) on_free(old);
    return r;
}
static unsigned x_zone_batch_malloc(malloc_zone_t *z, size_t n, void **out, unsigned want) {
    thread_counts *t = enter();
    unsigned got = malloc_zone_batch_malloc(z, n, out, want);
    if (outer(t)) for (unsigned i = 0; i < got; i++) on_alloc(out[i]);
    return got;
}
static void x_zone_batch_free(malloc_zone_t *z, void **ps, unsigned count) {
    thread_counts *t = enter();
    size_t total = 0;
    for (unsigned i = 0; i < count; i++) total += before_free(ps[i]);
    malloc_zone_batch_free(z, ps, count);
    if (outer(t)) on_free(total);
}
static void *x_zone_malloc_opts_np(malloc_zone_t *z, size_t a, size_t n, unsigned long long o) {
    thread_counts *t = enter(); void *p = malloc_zone_malloc_with_options_np(z, a, n, o); if (outer(t)) on_alloc(p); return p;
}
static void *x_tz_malloc_opts(malloc_zone_t *z, size_t a, size_t n, malloc_type_id_t_ id, unsigned long long o) {
    thread_counts *t = enter(); void *p = malloc_type_zone_malloc_with_options(z, a, n, id, o); if (outer(t)) on_alloc(p); return p;
}

// ---- anonymous mappings ----------------------------------------------------------------------

#define MAP_SLOTS (1u << 16)
static struct { uintptr_t addr; size_t len; } g_maps[MAP_SLOTS];
static os_unfair_lock g_maps_lock = OS_UNFAIR_LOCK_INIT;

static inline uint32_t slot_of(uintptr_t a) { return (uint32_t)((a >> 14) * 2654435761u) & (MAP_SLOTS - 1); }

static void map_record(uintptr_t a, size_t len) {
    os_unfair_lock_lock(&g_maps_lock);
    for (uint32_t i = slot_of(a), n = 0; n < MAP_SLOTS; i = (i + 1) & (MAP_SLOTS - 1), n++) {
        if (g_maps[i].addr == 0 || g_maps[i].addr == (uintptr_t)-1) {
            g_maps[i].addr = a;
            g_maps[i].len = len;
            break;
        }
    }
    os_unfair_lock_unlock(&g_maps_lock);
}

// The bytes of [a, a+len) a recorded mapping starting at `a` held; the rest of it stays recorded.
static size_t map_release(uintptr_t a, size_t len) {
    size_t got = 0;
    os_unfair_lock_lock(&g_maps_lock);
    for (uint32_t i = slot_of(a), n = 0; n < MAP_SLOTS && g_maps[i].addr != 0; i = (i + 1) & (MAP_SLOTS - 1), n++) {
        if (g_maps[i].addr == a) {
            size_t rec = g_maps[i].len;
            got = len < rec ? len : rec;
            g_maps[i].addr = (uintptr_t)-1; // tombstone
            os_unfair_lock_unlock(&g_maps_lock);
            if (rec > got) map_record(a + got, rec - got);
            return got;
        }
    }
    os_unfair_lock_unlock(&g_maps_lock);
    return got;
}

static void *x_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    void *p = mmap(addr, len, prot, flags, fd, off);
    thread_counts *inner = me();
    if (inner && inner->depth > 0) return p; // libmalloc's own mappings: counted as heap
    if (p != MAP_FAILED && (flags & MAP_ANON) && (flags & MAP_PRIVATE) && !(flags & MAP_FIXED) && fd == -1) {
        map_record((uintptr_t)p, len);
        atomic_fetch_add_explicit(&g_mapped_live, (int64_t)len, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_mapped_total, len, memory_order_relaxed);
        peak_all();
        thread_counts *t = me();
        if (t) t->mapped += len;
    }
    return p;
}

static int x_munmap(void *addr, size_t len) {
    int r = munmap(addr, len);
    thread_counts *inner = me();
    if (r == 0 && !(inner && inner->depth > 0)) {
        size_t got = map_release((uintptr_t)addr, len);
        if (got) {
            atomic_fetch_sub_explicit(&g_mapped_live, (int64_t)got, memory_order_relaxed);
            thread_counts *t = me();
            if (t) t->unmapped += got;
        }
    }
    return r;
}

#define INTERPOSE(repl, orig) \
    __attribute__((used)) static struct { const void *r, *o; } interpose_##orig \
        __attribute__((section("__DATA,__interpose"))) = {(const void *)repl, (const void *)orig}

INTERPOSE(x_malloc, malloc);
INTERPOSE(x_calloc, calloc);
INTERPOSE(x_valloc, valloc);
INTERPOSE(x_aligned_alloc, aligned_alloc);
INTERPOSE(x_posix_memalign, posix_memalign);
INTERPOSE(x_free, free);
INTERPOSE(x_realloc, realloc);
INTERPOSE(x_zone_malloc, malloc_zone_malloc);
INTERPOSE(x_zone_calloc, malloc_zone_calloc);
INTERPOSE(x_zone_valloc, malloc_zone_valloc);
INTERPOSE(x_zone_memalign, malloc_zone_memalign);
INTERPOSE(x_zone_free, malloc_zone_free);
INTERPOSE(x_zone_realloc, malloc_zone_realloc);
INTERPOSE(x_t_malloc, malloc_type_malloc);
INTERPOSE(x_t_calloc, malloc_type_calloc);
INTERPOSE(x_t_valloc, malloc_type_valloc);
INTERPOSE(x_t_aligned_alloc, malloc_type_aligned_alloc);
INTERPOSE(x_t_posix_memalign, malloc_type_posix_memalign);
INTERPOSE(x_t_free, malloc_type_free);
INTERPOSE(x_t_realloc, malloc_type_realloc);
INTERPOSE(x_tz_malloc, malloc_type_zone_malloc);
INTERPOSE(x_tz_calloc, malloc_type_zone_calloc);
INTERPOSE(x_tz_valloc, malloc_type_zone_valloc);
INTERPOSE(x_tz_memalign, malloc_type_zone_memalign);
INTERPOSE(x_tz_free, malloc_type_zone_free);
INTERPOSE(x_tz_realloc, malloc_type_zone_realloc);
INTERPOSE(x_reallocf, reallocf);
INTERPOSE(x_reallocarray, x_reallocarray_orig);
INTERPOSE(x_reallocarrayf, x_reallocarrayf_orig);
INTERPOSE(x_zone_batch_malloc, malloc_zone_batch_malloc);
INTERPOSE(x_zone_batch_free, malloc_zone_batch_free);
INTERPOSE(x_zone_malloc_opts_np, malloc_zone_malloc_with_options_np);
INTERPOSE(x_tz_malloc_opts, malloc_type_zone_malloc_with_options);
INTERPOSE(x_mmap, mmap);
INTERPOSE(x_munmap, munmap);

// ---- the reader ------------------------------------------------------------------------------

__attribute__((visibility("default"))) void xb_mem_read(xb_mem *out) {
    memset(out, 0, sizeof *out);
    out->live = atomic_load_explicit(&g_live, memory_order_relaxed);
    out->peak = atomic_load_explicit(&g_peak, memory_order_relaxed);
    out->allocated = atomic_load_explicit(&g_allocated, memory_order_relaxed);
    out->blocks = atomic_load_explicit(&g_blocks, memory_order_relaxed);
    task_vm_info_data_t vm;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) == KERN_SUCCESS) {
        out->footprint = vm.phys_footprint;
        out->footprint_peak = (uint64_t)vm.ledger_phys_footprint_peak;
    }
    thread_counts *t = me();
    if (t) {
        out->t_allocated = t->allocated;
        out->t_freed = t->freed;
        out->t_blocks = t->blocks;
    }
}

// The cheap read for phase scopes: this thread's counters only (no task_info).
__attribute__((visibility("default"))) void xb_mem_thread(uint64_t *allocated, uint64_t *freed, uint64_t *blocks) {
    thread_counts *t = me();
    *allocated = t ? t->allocated : 0;
    *freed = t ? t->freed : 0;
    *blocks = t ? t->blocks : 0;
}

__attribute__((visibility("default"))) void xb_mem_reset_peak(void) {
    atomic_store_explicit(&g_peak, atomic_load_explicit(&g_live, memory_order_relaxed), memory_order_relaxed);
}

// Anonymous private mappings, apart from the heap counters (see the file comment): bytes this
// thread mapped / unmapped since it started; the process' mapped bytes live and mapped since
// launch; the highest heap + mapped live since launch.
__attribute__((visibility("default"))) void xb_mem_mapped(uint64_t *mapped, uint64_t *unmapped, int64_t *live,
                                                          uint64_t *total, int64_t *peak_with_heap) {
    thread_counts *t = me();
    *mapped = t ? t->mapped : 0;
    *unmapped = t ? t->unmapped : 0;
    *live = atomic_load_explicit(&g_mapped_live, memory_order_relaxed);
    *total = atomic_load_explicit(&g_mapped_total, memory_order_relaxed);
    *peak_with_heap = atomic_load_explicit(&g_peak_all, memory_order_relaxed);
}
