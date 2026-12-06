#include "waydisplay/wd_eventfd.h"

#include <errno.h>
#include <stdint.h>
#include <unistd.h>

bool wd_eventfd_signal(int fd) {
    if (fd < 0)
    {
        return false;
    }

    const uint64_t value = 1;
    ssize_t        written;
    do
    {
        written = write(fd, &value, sizeof(value));
    } while (written < 0 && errno == EINTR);

    return written == (ssize_t)sizeof(value);
}

bool wd_eventfd_clear(int fd) {
    uint64_t value;
    ssize_t received;
    do
    {
        received = read(fd, &value, sizeof(value));
    } while (received < 0 && errno == EINTR);

    if (received == (ssize_t)sizeof(value) || (received < 0 && errno == EAGAIN))
    {
        return true;
    }
    if (received >= 0)
    {
        errno = EIO;
    }
    return false;
}
