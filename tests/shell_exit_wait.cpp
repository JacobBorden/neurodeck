// Linked only into the shutdown characterization copy of the shell.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <poll.h>
#include <string_view>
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

namespace {
bool unresolved = false;

class FailedDiagnostic final : public std::streambuf {
public:
    explicit FailedDiagnostic(bool partial) : partial_(partial), original_(std::cerr.rdbuf(this)) {
        std::cerr.exceptions(std::ios::badbit);
    }
    FailedDiagnostic(const FailedDiagnostic&) = delete;
    FailedDiagnostic& operator=(const FailedDiagnostic&) = delete;
    ~FailedDiagnostic() override {
        std::cerr.exceptions(std::ios::goodbit);
        std::cerr.rdbuf(original_);
    }

private:
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        const std::string_view bytes(data, static_cast<std::size_t>(size));
        if (partial_ && bytes == "Error polling child output: ") {
            std::fprintf(stderr, "fixture accepted prefix\n");
            return size;
        }
        std::fprintf(stderr, "fixture sink threw\n");
        struct WriteFailure {};
        errno = ERANGE;
        throw WriteFailure{};
    }
    bool partial_;
    std::streambuf* original_;
};
} // namespace

extern "C" int __real_poll(pollfd*, nfds_t, int);

extern "C" int __wrap_poll(pollfd* fds, nfds_t count, int timeout) {
    const char* fault = std::getenv("FIXTURE_POLL_THROW");
    if (!fault || !unresolved || count != 2 || timeout != -1) {
        return __real_poll(fds, count, timeout);
    }
    // The first child was reaped and the second is gated. Observe the third
    // exit without consuming it, before failing its capture and diagnostic.
    siginfo_t info{};
    if (waitid(P_ALL, 0, &info, WEXITED | WNOWAIT) != 0) std::abort();
    std::fprintf(stderr, "fixture deferred %ld\n", static_cast<long>(info.si_pid));
    const bool partial = std::strcmp(fault, "ENOMEM") == 0;
    static FailedDiagnostic sink(partial);
    errno = partial ? ENOMEM : EIO;
    return -1;
}

extern "C" pid_t __real_waitpid(pid_t, int*, int);

extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int options) {
    // The single foreground dispatcher first runs a finite command. Keep
    // its real wait, then inject failures for one live and one exited child.
    static bool collected = false;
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
    if (unresolved) {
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
    unresolved = true;
    std::fprintf(stderr, "fixture unresolved %ld\n", static_cast<long>(pid));
    errno = EIO;
    return -1;
}
