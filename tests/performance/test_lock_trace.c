#include "waydisplay/wd_lock_trace.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static bool done;

static void* signal_worker(void* unused) {
    (void)unused;
    pthread_mutex_lock(&lock);
    done = true;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
    return NULL;
}

int main(void) {
    pthread_t worker;
    wd_trace_register(WD_LOCK_NETWORK, &lock);
    pthread_mutex_lock(&lock);
    if (pthread_mutex_trylock(&lock) != EBUSY || pthread_create(&worker, NULL, signal_worker, NULL))
        return EXIT_FAILURE;
    while (!done)
        pthread_cond_wait(&ready, &lock);
    pthread_mutex_unlock(&lock);
    pthread_join(worker, NULL);
    pthread_cond_destroy(&ready);
    pthread_mutex_destroy(&lock);
    return EXIT_SUCCESS;
}
