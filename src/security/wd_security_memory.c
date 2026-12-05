#define _GNU_SOURCE
#include "wd_security_memory.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <sys/mman.h>

void* wd_security_secret_alloc(size_t size) {
    if (!size)
    {
        errno = EINVAL;
        return NULL;
    }
    void* ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
        return NULL;
    if (madvise(ptr, size, MADV_DONTDUMP) < 0)
    {
        int error = errno;
        munmap(ptr, size);
        errno = error;
        return NULL;
    }
    return ptr;
}
void wd_security_secret_free(void* ptr, size_t size) {
    if (!ptr)
        return;
    OPENSSL_cleanse(ptr, size);
    munmap(ptr, size);
}
