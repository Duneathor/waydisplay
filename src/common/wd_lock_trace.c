#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "waydisplay/wd_lock_trace.h"
#include "waydisplay/wd_time.h"

#include <errno.h>
#include <inttypes.h>
#include <link.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static const char* const names[] = {
    "network", "encode_pool", "frame_worker", "video_worker", "video_encoder",
    "remote_content", "tile_present", "present", "framebuffer", "generation",
    "retx", "config", "udp_processing", "dirty_rect", "video_frame",
    "tile_present_recycle", "input_timestamp", "tile_reassembly_timeout"
};
static const char* const events[] = {
    "timer_lateness", "pool_dispatch", "completion_wait", "render_present", "present_gap", "texture_upload", "encode_job"
};
_Static_assert(sizeof(names) / sizeof(*names) == WD_LOCK_COUNT, "missing lock name");
_Static_assert(sizeof(events) / sizeof(*events) == WD_TRACE_EVENT_COUNT, "missing event name");

struct histogram {
    uint64_t buckets[64];
    uint64_t count, total, slow, peak, peak_end;
    uintptr_t site;
};

struct lock_samples {
    struct histogram wait, hold;
    uint64_t busy, acquired;
    uintptr_t site;
};

static _Atomic uintptr_t addresses[WD_LOCK_COUNT];
static _Thread_local struct {
    struct lock_samples locks[WD_LOCK_COUNT];
    struct histogram spans[WD_TRACE_EVENT_COUNT];
    int active;
} samples;

static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_key_t exit_key;
static int key_ready;
static uintptr_t image_base;

static uint64_t percentile(const struct histogram* h, unsigned percent) {
    uint64_t target = (h->count * percent + 99) / 100;
    for (unsigned i = 0; i < 64; ++i)
    {
        if (target <= h->buckets[i])
        {
            const uint64_t upper = UINT64_C(1) << i;
            return upper < h->peak ? upper : h->peak;
        }
        target -= h->buckets[i];
    }
    return h->peak;
}

static void report(const char* name, const char* kind, const struct histogram* h, uint64_t busy) {
    if (!h->count && !busy)
        return;
    fprintf(stderr, "wd-trace tid=%ld name=%s kind=%s n=%" PRIu64 " try_busy=%" PRIu64 " slow_10us=%" PRIu64
            " total_ns=%" PRIu64 " p50_ns=%" PRIu64 " p95_ns=%" PRIu64 " p99_ns=%" PRIu64 " max_ns=%" PRIu64
            " peak_end_ns=%" PRIu64 " site=0x%" PRIxPTR "\n",
            (long)gettid(), name, kind, h->count, busy, h->slow, h->total, percentile(h, 50), percentile(h, 95),
            percentile(h, 99), h->peak, h->peak_end, h->site ? h->site - image_base : 0);
}

static void flush_thread(void* unused) {
    (void)unused;
    if (!samples.active)
        return;
    samples.active = 0;
    for (unsigned i = 0; i < WD_LOCK_COUNT; ++i)
    {
        report(names[i], "wait", &samples.locks[i].wait, samples.locks[i].busy);
        report(names[i], "hold", &samples.locks[i].hold, 0);
    }
    for (unsigned i = 0; i < WD_TRACE_EVENT_COUNT; ++i)
        report(events[i], "span", &samples.spans[i], 0);
}

static void flush_main(void) {
    flush_thread(NULL);
}

static int main_image(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    (void)data;
    image_base = info->dlpi_addr;
    return 1;
}

static void initialize(void) {
    dl_iterate_phdr(main_image, NULL);
    key_ready = pthread_key_create(&exit_key, flush_thread) == 0;
    atexit(flush_main);
}

static void activate(void) {
    if (!samples.active)
    {
        pthread_once(&once, initialize);
        samples.active = 1;
        if (key_ready)
            pthread_setspecific(exit_key, &samples);
    }
}

static void record(struct histogram* h, uint64_t start, uint64_t end, uintptr_t site) {
    const uint64_t ns = end > start ? end - start : 0;
    const unsigned bin = ns > 1 ? 64u - (unsigned)__builtin_clzll(ns - 1) : 0;
    h->buckets[bin < 64 ? bin : 63]++;
    h->count++;
    h->total += ns;
    h->slow += ns >= 10000;
    if (ns > h->peak)
    {
        h->peak = ns;
        h->peak_end = end;
        h->site = site;
    }
}

void wd_trace_span(enum wd_trace_event event, uint64_t start, uint64_t end) {
    if (!start)
        return;
    activate();
    record(&samples.spans[event], start, end, 0);
}

void wd_trace_register(enum wd_trace_lock id, void* mutex) {
    pthread_once(&once, initialize);
    atomic_store_explicit(&addresses[id], (uintptr_t)mutex, memory_order_relaxed);
}

static struct lock_samples* lookup(pthread_mutex_t* mutex) {
    for (unsigned i = 0; i < WD_LOCK_COUNT; ++i)
    {
        if (atomic_load_explicit(&addresses[i], memory_order_relaxed) == (uintptr_t)mutex)
        {
            activate();
            return &samples.locks[i];
        }
    }
    return NULL;
}

/* GNU ld wraps references in the executable, including inlined std::mutex.
 * Preserve the original blocking operations and never log while sampling. */
#define CALLER ((uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) - 1u)
#define WRAPPED(name, args) int __real_##name args; int __wrap_##name args
WRAPPED(pthread_mutex_lock, (pthread_mutex_t*));
WRAPPED(pthread_mutex_trylock, (pthread_mutex_t*));
WRAPPED(pthread_mutex_unlock, (pthread_mutex_t*));
WRAPPED(pthread_mutex_destroy, (pthread_mutex_t*));
WRAPPED(pthread_cond_wait, (pthread_cond_t*, pthread_mutex_t*));

static int acquire(pthread_mutex_t* mutex, int (*operation)(pthread_mutex_t*), uintptr_t site) {
    struct lock_samples* s = lookup(mutex);
    if (!s)
        return operation(mutex);
    const uint64_t start = wd_now_ns();
    const int result = operation(mutex);
    if (!result)
    {
        s->site = site;
        s->acquired = wd_now_ns();
        record(&s->wait, start, s->acquired, site);
    }
    else if (result == EBUSY)
        ++s->busy;
    return result;
}

int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
    return acquire(mutex, __real_pthread_mutex_lock, CALLER);
}

int __wrap_pthread_mutex_trylock(pthread_mutex_t* mutex) {
    return acquire(mutex, __real_pthread_mutex_trylock, CALLER);
}

static void end_hold(struct lock_samples* s) {
    if (s && s->acquired)
    {
        record(&s->hold, s->acquired, wd_now_ns(), s->site);
        s->acquired = 0;
    }
}

int __wrap_pthread_mutex_unlock(pthread_mutex_t* mutex) {
    end_hold(lookup(mutex));
    return __real_pthread_mutex_unlock(mutex);
}

int __wrap_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    struct lock_samples* s = lookup(mutex);
    end_hold(s);
    const int result = __real_pthread_cond_wait(cond, mutex);
    if (s && !result)
    {
        s->site = CALLER;
        s->acquired = wd_now_ns();
    }
    return result;
}

int __wrap_pthread_mutex_destroy(pthread_mutex_t* mutex) {
    const int result = __real_pthread_mutex_destroy(mutex);
    if (!result)
    {
        for (unsigned i = 0; i < WD_LOCK_COUNT; ++i)
        {
            uintptr_t expected = (uintptr_t)mutex;
            atomic_compare_exchange_strong_explicit(&addresses[i], &expected, 0, memory_order_relaxed, memory_order_relaxed);
        }
    }
    return result;
}
