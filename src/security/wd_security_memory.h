#pragma once
#include <stddef.h>

/* Dedicated Linux mappings for long-lived application-owned secret state.
 * No page sharing with ordinary heap objects, no per-packet allocation.
 * Fails closed if exclusion from normal core dumps cannot be established.
 * Does not lock pages, protect provider internals or protect against ptrace. */
void* wd_security_secret_alloc(size_t size);
void  wd_security_secret_free(void* ptr, size_t size);
