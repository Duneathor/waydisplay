#define _GNU_SOURCE
#include "wd_security_storage.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int close_error(int fd, int error) {
    if (fd >= 0)
        close(fd);
    errno = error;
    return -1;
}

static int check_dir(int fd, int private_dir) {
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -1;
    if (!S_ISDIR(st.st_mode) ||
        (private_dir ? (st.st_uid != geteuid() || (st.st_mode & 07777) != 0700)
                     : ((st.st_uid != 0 && st.st_uid != geteuid()) || ((st.st_mode & 0022) && !(st.st_mode & S_ISVTX)))))
    {
        errno = EACCES;
        return -1;
    }
    return 0;
}

int wd_security_storage_open_path(const char* path, int create) {
    if (!path || path[0] != '/' || !path[1])
    {
        errno = EINVAL;
        return -1;
    }
    char* copy = strdup(path + 1);
    if (!copy)
        return -1;
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
    {
        free(copy);
        return -1;
    }
    char* cursor = copy;
    char* name;
    while ((name = strsep(&cursor, "/")) != NULL)
    {
        if (!*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        {
            free(copy);
            return close_error(fd, EINVAL);
        }
        int child = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child < 0 && errno == ENOENT && create)
        {
            int made = mkdirat(fd, name, 0700);
            if ((made < 0 && errno != EEXIST) || (made == 0 && fsync(fd) < 0))
            {
                int error = errno;
                free(copy);
                return close_error(fd, error);
            }
            child = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        if (child < 0 || check_dir(child, cursor == NULL) < 0)
        {
            int error = errno;
            if (child >= 0)
                close(child);
            free(copy);
            return close_error(fd, error);
        }
        close(fd);
        fd = child;
    }
    free(copy);
    return fd;
}

int wd_security_storage_open(int create) {
    const char* base   = getenv("XDG_CONFIG_HOME");
    const char* suffix = "/waydisplay/security";
    if (!base || !*base)
    {
        base   = getenv("HOME");
        suffix = "/.config/waydisplay/security";
    }
    if (!base || base[0] != '/')
    {
        errno = EINVAL;
        return -1;
    }
    char*  path = NULL;
    size_t len  = strlen(base);
    while (len > 1 && base[len - 1] == '/')
        --len;
    if (len > INT_MAX)
    {
        errno = EINVAL;
        return -1;
    }
    if (asprintf(&path, "%.*s%s", (int)(len == 1 ? 0 : len), base, suffix) < 0)
        return -1;
    int fd    = wd_security_storage_open_path(path, create);
    int error = errno;
    free(path);
    errno = error;
    return fd;
}

int wd_security_storage_open_dir(int parent, const char* name) {
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (check_dir(fd, 1) < 0)
        return close_error(fd, errno);
    return fd;
}

int wd_security_storage_read(int dir, const char* name, unsigned char* data, size_t capacity, size_t* length) {
    *length = 0;
    int fd  = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) < 0)
        return close_error(fd, errno);
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0600 || st.st_nlink != 1)
    {
        return close_error(fd, EACCES);
    }
    if (st.st_size < 0 || (uintmax_t)st.st_size > capacity)
        return close_error(fd, EFBIG);
    size_t used = 0;
    while (used < capacity)
    {
        ssize_t n = read(fd, data + used, capacity - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return close_error(fd, errno);
        if (n == 0)
            break;
        used += (size_t)n;
    }
    unsigned char extra;
    ssize_t       n;
    do
    {
        n = read(fd, &extra, 1);
    } while (n < 0 && errno == EINTR);
    if (n != 0)
        return close_error(fd, n < 0 ? errno : EFBIG);
    if (close(fd) < 0)
        return -1;
    *length = used;
    return 0;
}

int wd_security_storage_temp_name(char* name, size_t capacity) {
    unsigned char random[16];
    if (capacity < 38 || RAND_bytes(random, sizeof(random)) != 1)
    {
        errno = EIO;
        return -1;
    }
    memcpy(name, ".tmp-", 5);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(random); ++i)
    {
        name[5 + 2 * i] = hex[random[i] >> 4];
        name[6 + 2 * i] = hex[random[i] & 15];
    }
    name[37] = '\0';
    return 0;
}

int wd_security_storage_write(int dir, const char* name, const void* data, size_t length, int replace) {
    char temp[38];
    if (wd_security_storage_temp_name(temp, sizeof(temp)) < 0)
        return -1;
    int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    const unsigned char* bytes = data;
    int                  error = 0;
    if (fchmod(fd, 0600) < 0)
        error = errno;
    while (!error && length)
    {
        ssize_t n = write(fd, bytes, length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            error = n < 0 ? errno : EIO;
            break;
        }
        bytes += n;
        length -= (size_t)n;
    }
    if (!error && fsync(fd) < 0)
        error = errno;
    if (close(fd) < 0 && !error)
        error = errno;
    if (!error && renameat2(dir, temp, dir, name, replace ? 0u : RENAME_NOREPLACE) < 0)
        error = errno;
    if (!error && fsync(dir) < 0)
        error = errno;
    if (error)
    {
        unlinkat(dir, temp, 0);
        errno = error;
        return -1;
    }
    return 0;
}
