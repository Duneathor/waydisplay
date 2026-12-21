#pragma once

#include <windows.h>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <stdexcept>
#include <sys/stat.h>

namespace waydisplay {

// Redirect the CRT streams for one connection attempt. Restore both before
// returning to the dialog, including when the second redirection fails.
class SessionLog {
    int savedOut = -1, savedErr = -1;

    static void restore(FILE* stream, int saved) {
        if (saved < 0) return;
        std::fflush(stream);
        _dup2(saved, _fileno(stream));
        _close(saved);
        std::clearerr(stream);
    }

  public:
    SessionLog() = default;
    SessionLog(const SessionLog&) = delete;
    SessionLog& operator=(const SessionLog&) = delete;

    void open() {
        // Relative to the caller's working directory, including shortcut "Start in".
        int fd = _wopen(L"waydisplay-client.log", _O_WRONLY | _O_CREAT | _O_APPEND | _O_TEXT | _O_NOINHERIT,
                        _S_IREAD | _S_IWRITE);
        if (fd < 0)
            throw std::runtime_error("Cannot open waydisplay-client.log in the working directory. Check write permissions or disable logging.");
        savedOut = _dup(_fileno(stdout));
        savedErr = _dup(_fileno(stderr));
        bool redirected = savedOut >= 0 && savedErr >= 0 &&
                          _dup2(fd, _fileno(stdout)) == 0 && _dup2(fd, _fileno(stderr)) == 0;
        _close(fd);
        if (!redirected) throw std::runtime_error("Cannot redirect output to waydisplay-client.log.");
        SYSTEMTIME time{};
        GetSystemTime(&time);
        std::printf("\n--- WayDisplay %04u-%02u-%02u %02u:%02u:%02u UTC ---\n",
                    unsigned(time.wYear), unsigned(time.wMonth), unsigned(time.wDay),
                    unsigned(time.wHour), unsigned(time.wMinute), unsigned(time.wSecond));
    }

    ~SessionLog() {
        restore(stderr, savedErr);
        restore(stdout, savedOut);
    }
};

} // namespace waydisplay
