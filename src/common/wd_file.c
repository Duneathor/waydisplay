#define _GNU_SOURCE
#include "waydisplay/wd_file.h"
#include "waydisplay/wd_log.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* One explicitly named local file, one read credit in flight. Neither
 * filenames nor directory operations are accepted from a remote system. */
struct wd_file {
    int         fd;
    bool        sending, active, done;
    const char* path;
    char*       partial;
    uint64_t    offset, total, checksum, expected;
    uint64_t*   checkpoints;
};

/* Rolling FNV-1a detects a wrong partial file. Authentication, when enabled,
 * belongs to the transport. Index the source once before starting the session
 * so a resume request costs at most one extra block read. */
static uint64_t update(uint64_t h, const uint8_t* p, size_t n) {
    while (n--)
        h = (h ^ *p++) * UINT64_C(1099511628211);
    return h;
}
static bool read_at(int fd, uint8_t* p, size_t n, uint64_t offset) {
    while (n)
    {
        ssize_t k = pread(fd, p, n, (off_t)offset);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0)
            return false;
        n -= (size_t)k;
        p += k;
        offset += (size_t)k;
    }
    return true;
}

void wd_file_close(struct wd_file* f) {
    if (!f)
        return;
    if (f->fd >= 0)
        close(f->fd);
    free(f->checkpoints);
    free(f->partial);
    free(f);
}
struct wd_file* wd_file_open(const char* path, bool sending) {
    struct wd_file* f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->fd      = -1;
    f->path    = path;
    f->sending = sending;
    struct stat st;
    int         flags = O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    if (sending)
        f->fd = open(path, flags | O_RDONLY);
    else
    {
        if (lstat(path, &st) == 0 || errno != ENOENT)
            goto fail;
        char* name = NULL;
        if (asprintf(&name, "%s.waydisplay-part", path) < 0)
            goto fail;
        f->partial = name;
        f->fd      = open(name, flags | O_RDWR | O_CREAT, 0600);
    }
    if (f->fd < 0 || fstat(f->fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > WD_FILE_MAX_BYTES)
        goto fail;
    if (!sending && (st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 077) || flock(f->fd, LOCK_EX | LOCK_NB)))
        goto fail;
    uint64_t size = (uint64_t)st.st_size;
    f->checksum   = UINT64_C(14695981039346656037);
    if (sending)
    {
        f->total       = size;
        f->checkpoints = calloc(1 + size / WD_FILE_CHUNK, sizeof(uint64_t));
        if (!f->checkpoints)
            goto fail;
        f->checkpoints[0] = f->checksum;
    }
    while (f->offset < size)
    {
        uint8_t block[WD_FILE_CHUNK];
        size_t  n = (size_t)(size - f->offset);
        if (n > sizeof(block))
            n = sizeof(block);
        if (!read_at(f->fd, block, n, f->offset))
            goto fail;
        f->checksum = update(f->checksum, block, n);
        f->offset += n;
        if (sending && !(f->offset % WD_FILE_CHUNK))
            f->checkpoints[f->offset / WD_FILE_CHUNK] = f->checksum;
    }
    if (sending)
        f->expected = f->checksum;
    return f;
fail:
    wd_file_close(f);
    return NULL;
}

static bool publish(struct wd_file* f) {
    struct stat a, b;
    return f->checksum == f->expected && !fsync(f->fd) && !fstat(f->fd, &a) && (uint64_t)a.st_size == f->total && a.st_nlink == 1 &&
           !lstat(f->partial, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
           !renameat2(AT_FDCWD, f->partial, AT_FDCWD, f->path, RENAME_NOREPLACE);
}
uint32_t wd_file_step(struct wd_file* f, uint8_t session, uint64_t token, const void* data, uint32_t length, void* output) {
    struct wd_file_header h = {0}, r = {.session_id = session, .connection_token = token};
    uint8_t*              block = (uint8_t*)output + sizeof(r);
    uint32_t              n     = 0;
    if (data)
    {
        if (length < sizeof(h) || length > sizeof(h) + WD_FILE_CHUNK)
            return 0;
        memcpy(&h, data, sizeof(h));
        if (h.session_id != session || h.connection_token != token)
            return 0;
        if (h.operation == WD_FILE_CANCEL)
        {
            if (f)
                wd_log_status("File transfer declined or interrupted. Partial data retained.");
            return 0;
        }
        if (h.operation != WD_FILE_DATA && length != sizeof(h))
            goto cancel;
    }
    if (!f || f->done)
        goto cancel;
    if (!data && !f->sending)
    {
        r.operation = WD_FILE_QUERY;
        goto reply;
    }
    if (f->sending)
    {
        if (!data || h.operation == WD_FILE_QUERY)
        {
            f->active   = false;
            r.operation = WD_FILE_OFFER;
            r.total     = f->total;
            r.checksum  = f->expected;
            goto reply;
        }
        if (h.offset > f->total || h.total != f->total)
            goto cancel;
        if (h.operation == WD_FILE_DONE && h.offset == f->total && h.checksum == f->expected)
            goto done;
        if (h.operation != WD_FILE_READ || h.offset == f->total)
            goto cancel;
        size_t   tail  = (size_t)(h.offset % WD_FILE_CHUNK);
        uint64_t start = h.offset - tail;
        if (tail && !read_at(f->fd, block, tail, start))
            goto cancel;
        uint64_t prefix = update(f->checkpoints[start / WD_FILE_CHUNK], block, tail);
        if (h.checksum != prefix || (f->active && h.offset != f->offset))
            goto cancel;
        f->active = true;
        n         = (uint32_t)(f->total - h.offset);
        if (n > WD_FILE_CHUNK - tail)
            n = WD_FILE_CHUNK - (uint32_t)tail;
        if (!read_at(f->fd, block, n, h.offset))
            goto cancel;
        r.operation = WD_FILE_DATA;
        r.offset    = h.offset;
        r.total     = f->total;
        r.checksum  = update(prefix, block, n);
        f->offset   = h.offset + n;
        if (r.checksum != (f->offset == f->total ? f->expected : f->checkpoints[f->offset / WD_FILE_CHUNK]))
            goto cancel;
        goto reply;
    }
    if (h.operation == WD_FILE_OFFER)
    {
        if (h.total > WD_FILE_MAX_BYTES || f->offset > h.total)
            goto cancel;
        f->total    = h.total;
        f->expected = h.checksum;
        f->active   = true;
        wd_log_status("Receiving file from offset %llu of %llu bytes", (unsigned long long)f->offset, (unsigned long long)f->total);
    }
    else
    {
        const uint8_t* bytes = (const uint8_t*)data + sizeof(h);
        size_t         size  = length - sizeof(h);
        if (!f->active || h.operation != WD_FILE_DATA || h.offset != f->offset || h.total != f->total || !size ||
            size > f->total - f->offset || update(f->checksum, bytes, size) != h.checksum)
            goto cancel;
        if (pwrite(f->fd, bytes, size, (off_t)f->offset) != (ssize_t)size)
            goto cancel;
        f->checksum = h.checksum;
        f->offset += size;
    }
    r.total    = f->total;
    r.offset   = f->offset;
    r.checksum = f->checksum;
    if (f->offset < f->total)
    {
        r.operation = WD_FILE_READ;
        goto reply;
    }
    if (!publish(f))
        goto cancel;
    r.operation = WD_FILE_DONE;
done:
    f->done = true;
    wd_log_status("File transfer complete (%llu bytes)", (unsigned long long)f->total);
    if (f->sending)
        return 0;
    goto reply;
cancel:
    if (f)
        wd_log_status("File transfer stopped. Check the selected file and partial data.");
    r.operation = WD_FILE_CANCEL;
    n           = 0;
reply:
    memcpy(output, &r, sizeof(r));
    return (uint32_t)sizeof(r) + n;
}
