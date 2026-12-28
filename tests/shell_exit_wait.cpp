// Linked only into the shutdown characterization copy of the shell.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <system_error>
#include <sys/wait.h>

// Model std::async startup failures before any reader owns the line.
// This avoids exhausting host resources or depending on a library's ABI.
void inject_reader_startup_error() {
    const char* error = std::getenv("FIXTURE_READER_ERROR");
    if (!error) return;
    std::fprintf(stderr, "fixture reader %s\n", error);
    if (std::strcmp(error, "EAGAIN") == 0) {
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    }
    if (std::strcmp(error, "bad_alloc") == 0) throw std::bad_alloc{};
    std::abort();
}

extern "C" pid_t __real_waitpid(pid_t, int*, int);

extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int options) {
    // The single foreground dispatcher first runs a finite command. Keep
    // its real wait, then inject failures for one live and one exited child.
    static bool collected = false;
    static bool injected = false;
    static bool deferred = false;
    if (options != 0 || pid <= 0 || deferred) {
        // A scan marker lets the supervisor release the gated child. Emit
        // it only after the wait so that the first live scan is observable.
        const pid_t result = __real_waitpid(pid, status, options);
        const int wait_error = errno;
        std::fprintf(stderr, "fixture %s %ld\n", options == WNOHANG ? "scan" : "unexpected",
                     static_cast<long>(pid));
        errno = wait_error;
        return result;
    }
    if (injected) {
        // Make the third child waitable before returning control to the shell.
        siginfo_t info{};
        if (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT) != 0) return -1;
        // Model another owner collecting the child before the final scan.
        if (std::getenv("FIXTURE_STEAL_WAIT") && __real_waitpid(pid, nullptr, 0) != pid) return -1;
        deferred = true;
        std::fprintf(stderr, "fixture deferred %ld\n", static_cast<long>(pid));
        errno = EIO;
        return -1;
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
