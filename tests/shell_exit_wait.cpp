// Linked only into the shutdown characterization copy of the shell.
#include <cerrno>
#include <cstdio>
#include <sys/wait.h>

extern "C" pid_t __real_waitpid(pid_t, int*, int);

extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int options) {
    // The single foreground dispatcher first runs a finite command. Keep
    // its real wait (including retries), then fail one wait on a live child.
    static bool collected = false;
    static bool injected = false;
    if (pid <= 0 || options != 0 || injected) {
        return __real_waitpid(pid, status, options);
    }
    if (!collected) {
        const pid_t result = __real_waitpid(pid, status, options);
        if (result == pid) {
            collected = true;
            std::fprintf(stderr, "fixture collected %ld\n", static_cast<long>(pid));
        }
        return result;
    }

    const pid_t result = __real_waitpid(pid, status, WNOHANG);
    if (result != 0) return result;
    injected = true;
    std::fprintf(stderr, "fixture unresolved %ld\n", static_cast<long>(pid));
    errno = EIO;
    return -1;
}
