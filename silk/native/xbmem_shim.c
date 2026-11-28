// The Silk harness's window onto memprobe/libxbmem.dylib (memory runs: DYLD_INSERT_LIBRARIES).
// Looks the probe up once with dlsym; without it every read is zero and xb_shim_enabled is 0.
//
// Silk's system allocator takes blocks under 256 KiB from malloc/calloc and maps pages of its own
// for larger ones (silk.mem.allocator), so the harness's "heap" is both: the probe's malloc
// counters plus its anonymous-mmap counters.
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    int64_t live, peak;
    uint64_t allocated, blocks, footprint, footprint_peak, t_allocated, t_freed, t_blocks;
} xb_mem;

static void (*read_fn)(xb_mem *);
static void (*thread_fn)(uint64_t *, uint64_t *, uint64_t *);
static void (*mapped_fn)(uint64_t *, uint64_t *, int64_t *, uint64_t *, int64_t *);

static int on(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        read_fn = dlsym(RTLD_DEFAULT, "xb_mem_read");
        thread_fn = dlsym(RTLD_DEFAULT, "xb_mem_thread");
        mapped_fn = dlsym(RTLD_DEFAULT, "xb_mem_mapped");
    });
    return read_fn && thread_fn && mapped_fn;
}

static void xb_shim_read6(double *out);

uint32_t xb_shim_enabled(void) { return on() ? 1 : 0; }

// Bytes this thread allocated and freed since it started (heap + mapped).
void xb_shim_thread(uint64_t *allocated, uint64_t *freed) {
    *allocated = 0;
    *freed = 0;
    if (!on()) return;
    uint64_t a, f, b, m, u, total;
    int64_t live, peak;
    thread_fn(&a, &f, &b);
    mapped_fn(&m, &u, &live, &total, &peak);
    *allocated = a + m;
    *freed = f + u;
}

// Process readings, in bytes: heap+mapped live and its peak, mapped live, heap+mapped allocated
// since launch, phys_footprint and its peak.
void xb_shim_process(double *live_, double *peak_, double *mapped_, double *allocated_, double *footprint_,
                     double *footprint_peak_) {
    double out[6] = {0};
    xb_shim_read6(out);
    *live_ = out[0];
    *peak_ = out[1];
    *mapped_ = out[2];
    *allocated_ = out[3];
    *footprint_ = out[4];
    *footprint_peak_ = out[5];
}

static void xb_shim_read6(double *out) {
    if (!on()) return;
    xb_mem s;
    read_fn(&s);
    uint64_t m, u, total;
    int64_t live, peak;
    mapped_fn(&m, &u, &live, &total, &peak);
    out[0] = (double)(s.live + live);
    out[1] = (double)peak;
    out[2] = (double)live;
    out[3] = (double)(s.allocated + total);
    out[4] = (double)s.footprint;
    out[5] = (double)s.footprint_peak;
}

// phys_footprint in bytes (0 outside memory runs): process-wide, page-granular.
double xb_shim_footprint(void) {
    if (!on()) return 0;
    task_vm_info_data_t vm;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) != KERN_SUCCESS) return 0;
    return (double)vm.phys_footprint;
}
