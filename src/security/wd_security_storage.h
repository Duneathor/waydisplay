#pragma once

#include <stddef.h>

/* Local configuration only, never called on a transport hot path. All returned
 * descriptors are owned by the caller. Return -1 with errno on failure. */
int wd_security_storage_open(int create);
int wd_security_storage_open_path(const char* absolute_path, int create);
int wd_security_storage_open_dir(int parent, const char* name);
int wd_security_storage_read(int dir, const char* name, unsigned char* data, size_t capacity, size_t* length);
int wd_security_storage_write(int dir, const char* name, const void* data, size_t length, int replace);
int wd_security_storage_temp_name(char* name, size_t capacity);
