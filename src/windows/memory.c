#include "wd_security_memory.h"
#include <windows.h>

void* wd_security_secret_alloc(size_t size) {
    return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}
void wd_security_secret_free(void* ptr, size_t size) {
    if (ptr) {
        SecureZeroMemory(ptr, size);
        VirtualFree(ptr, 0, MEM_RELEASE);
    }
}
