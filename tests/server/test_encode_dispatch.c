#include "wd_encode_dispatch.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static void test_order(void) {
    struct wd_encode_dispatch dispatch;
    CHECK(wd_encode_dispatch_init(&dispatch));
    CHECK(!wd_encode_dispatch_start(&dispatch, 0));
    CHECK(!wd_encode_dispatch_start(&dispatch, WD_ENCODE_BATCH_LIMIT + 1));
    CHECK(wd_encode_dispatch_start(&dispatch, 5));
    uint16_t index = 0;
    for (unsigned i = 0; i < 5; ++i)
        CHECK(wd_encode_dispatch_claim(&dispatch, &index) && index == i);
    CHECK(!wd_encode_dispatch_claim(&dispatch, &index));

    uint16_t out[4];
    wd_encode_dispatch_publish(&dispatch, 3);
    wd_encode_dispatch_publish(&dispatch, 1);
    wd_encode_dispatch_publish(&dispatch, 4);
    CHECK(!wd_encode_dispatch_drain(&dispatch, out, 0));
    CHECK(wd_encode_dispatch_drain(&dispatch, out, 2) == 2 && out[0] == 3 && out[1] == 1);
    CHECK(!wd_encode_dispatch_start(&dispatch, 1));
    wd_encode_dispatch_publish(&dispatch, 2);
    wd_encode_dispatch_publish(&dispatch, 0);
    CHECK(wd_encode_dispatch_drain(&dispatch, out, 4) == 1 && out[0] == 4);
    CHECK(wd_encode_dispatch_drain(&dispatch, out, 4) == 2 && out[0] == 2 && out[1] == 0);
    CHECK(wd_encode_dispatch_drain(&dispatch, out, 4) == 0);
    CHECK(dispatch.depth_peak == 3 && dispatch.depth_sum == 9);
    wd_encode_dispatch_destroy(&dispatch);
}

struct test_pool {
    struct wd_encode_dispatch dispatch;
    pthread_mutex_t lock;
    pthread_cond_t work;
    unsigned generation;
    unsigned results[WD_ENCODE_BATCH_LIMIT];
    bool running;
};

static void* worker(void* data) {
    struct test_pool* pool = data;
    pthread_mutex_lock(&pool->lock);
    while (pool->running)
    {
        uint16_t index;
        if (!wd_encode_dispatch_claim(&pool->dispatch, &index))
        {
            pthread_cond_wait(&pool->work, &pool->lock);
            continue;
        }
        const unsigned generation = pool->generation;
        pthread_mutex_unlock(&pool->lock);
        for (;;)
        {
            if ((generation + index) % 3 == 0)
                sched_yield();
            pool->results[index] = generation;
            uint16_t next;
            const bool more = wd_encode_dispatch_claim(&pool->dispatch, &next);
            wd_encode_dispatch_publish(&pool->dispatch, index);
            if (!more)
                break;
            index = next;
        }
        pthread_mutex_lock(&pool->lock);
    }
    pthread_mutex_unlock(&pool->lock);
    return NULL;
}

static void test_reuse(void) {
    struct test_pool pool = {.lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .running = true};
    pthread_t threads[WD_STREAM_ENCODER_MAX_THREADS];
    CHECK(wd_encode_dispatch_init(&pool.dispatch));
    for (unsigned i = 0; i < WD_STREAM_ENCODER_MAX_THREADS; ++i)
        CHECK(!pthread_create(&threads[i], NULL, worker, &pool));

    /* No end-of-batch barrier. A delayed publisher can still be returning
     * when the owner consumes the last result and starts the next batch. */
    for (unsigned run = 1; run <= 10000; ++run)
    {
        const uint16_t count = 1 + run % WD_ENCODE_BATCH_LIMIT;
        pthread_mutex_lock(&pool.lock);
        pool.generation = run;
        CHECK(wd_encode_dispatch_start(&pool.dispatch, count));
        if (count == 1)
            pthread_cond_signal(&pool.work);
        else
            pthread_cond_broadcast(&pool.work);
        pthread_mutex_unlock(&pool.lock);

        bool seen[WD_ENCODE_BATCH_LIMIT] = {false};
        uint16_t out[4];
        unsigned received = 0;
        for (;;)
        {
            const uint16_t n = wd_encode_dispatch_drain(&pool.dispatch, out, 1 + run % 4);
            if (!n)
                break;
            for (unsigned i = 0; i < n; ++i)
            {
                CHECK(out[i] < count && !seen[out[i]]);
                CHECK(pool.results[out[i]] == run);
                seen[out[i]] = true;
                ++received;
            }
        }
        CHECK(received == count);
        CHECK(pool.dispatch.depth_peak && pool.dispatch.depth_peak <= count);
    }

    pthread_mutex_lock(&pool.lock);
    pool.running = false;
    pthread_cond_broadcast(&pool.work);
    pthread_mutex_unlock(&pool.lock);
    for (unsigned i = 0; i < WD_STREAM_ENCODER_MAX_THREADS; ++i)
        CHECK(!pthread_join(threads[i], NULL));
    pthread_cond_destroy(&pool.work);
    pthread_mutex_destroy(&pool.lock);
    wd_encode_dispatch_destroy(&pool.dispatch);
}

int main(void) {
    test_order();
    test_reuse();
    return 0;
}
