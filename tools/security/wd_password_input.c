#define _POSIX_C_SOURCE 200809L
#include "wd_password_input.h"
#include "wd_security_credentials.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;
static void interrupt_prompt(int sig) { interrupted = sig; }

static int read_password(int fd, int tty, unsigned char* out, size_t* length) {
    size_t n = 0;
    for (;;) {
        if (tty) {
            if (interrupted) { errno = EINTR; return -1; }
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int rc = poll(&pfd, 1, 200);
            if (rc == 0) continue;
            if (rc < 0) return -1;
        }
        unsigned char byte = 0;
        ssize_t got = read(fd, &byte, 1);
        if (got < 0) {
            if (tty && (errno == EAGAIN || (errno == EINTR && !interrupted))) continue;
            OPENSSL_cleanse(&byte, sizeof(byte)); return -1;
        }
        if (got == 0 || (tty && byte == '\n')) {
            OPENSSL_cleanse(&byte, sizeof(byte));
            if (tty && got == 0) { errno = EINVAL; return -1; }
            break;
        }
        if (n == WD_SECURITY_PASSWORD_MAX_BYTES || !byte) {
            OPENSSL_cleanse(&byte, sizeof(byte)); errno = EINVAL; return -1;
        }
        out[n++] = byte;
        OPENSSL_cleanse(&byte, sizeof(byte));
    }
    if (!wd_security_password_valid(out, n)) { errno = EINVAL; return -1; }
    *length = n;
    return 0;
}

static int prompt(int fd, const char* message, unsigned char* out, size_t* length) {
    size_t n = strlen(message);
    if (write(fd, message, n) != (ssize_t)n) { errno = EIO; return -1; }
    int rc = read_password(fd, 1, out, length);
    int error = errno;
    /* The visual newline is best effort. Preserve the password read result. */
    while (write(fd, "\n", 1) < 0 && errno == EINTR && !interrupted) {
    }
    errno = error;
    return rc;
}

static int password_input(int input_fd, unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length,
    bool confirm) {
    *length = 0;
    OPENSSL_cleanse(out, WD_SECURITY_PASSWORD_MAX_BYTES + 1u);
    if (input_fd >= 0) {
        /* Never read a terminal with echo enabled, even via an explicit fd. */
        if (isatty(input_fd)) { errno = EINVAL; return -1; }
        int rc = read_password(input_fd, 0, out, length);
        if (rc < 0) OPENSSL_cleanse(out, WD_SECURITY_PASSWORD_MAX_BYTES + 1u);
        return rc;
    }
    int fd = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return -1;
    struct termios saved, hidden;
    unsigned char confirmation[WD_SECURITY_PASSWORD_MAX_BYTES + 1u] = {0};
    size_t confirmed = 0;
    int rc = -1, changed = 0;
    const int signals[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU };
    struct sigaction old[sizeof(signals)/sizeof(signals[0])], action = {0};
    size_t installed = 0;
    interrupted = 0;
    if (tcgetpgrp(fd) != getpgrp()) { errno = EACCES; goto done; }
    if (tcgetattr(fd, &saved) < 0) goto done;
    action.sa_handler = interrupt_prompt;
    sigemptyset(&action.sa_mask);
    for (; installed < sizeof(signals)/sizeof(signals[0]); ++installed)
        if (sigaction(signals[installed], &action, &old[installed]) < 0) goto done;
    hidden = saved;
    hidden.c_lflag |= ICANON | ISIG;
    hidden.c_lflag &= (tcflag_t)~(ECHO | ECHONL);
    if (tcsetattr(fd, TCSAFLUSH, &hidden) < 0) goto done;
    changed = 1;
    if (prompt(fd, confirm ? "New password: " : "WayDisplay password: ", out, length) < 0) goto done;
    if (confirm) {
        if (prompt(fd, "Confirm password: ", confirmation, &confirmed) < 0) goto done;
        if (*length != confirmed || CRYPTO_memcmp(out, confirmation, confirmed) != 0) { errno = EINVAL; goto done; }
    }
    rc = 0;
done:
    {
        int error = errno;
        if (changed) {
            int restored;
            do { restored = tcsetattr(fd, TCSAFLUSH, &saved); } while (restored < 0 && errno == EINTR);
            if (restored < 0) { rc = -1; error = errno; }
        }
        if (interrupted) { rc = -1; error = EINTR; }
        while (installed) { --installed; (void)sigaction(signals[installed], &old[installed], NULL); }
        close(fd);
        OPENSSL_cleanse(confirmation, sizeof(confirmation));
        if (rc < 0) { OPENSSL_cleanse(out, WD_SECURITY_PASSWORD_MAX_BYTES + 1u); *length = 0; }
        errno = error;
    }
    return rc;
}

int wd_password_input(int fd, unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length) {
    return password_input(fd, out, length, true);
}
int wd_password_login(unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length) {
    return password_input(-1, out, length, false);
}
