#include "commands/exec_command.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <string>
#include <streambuf>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr std::string_view diagnostic_prefix = "Error polling child output: ";
std::array<int, 2> readers{-1, -1};
int poll_calls = 0;

struct DiagnosticWriteFailure {};

class ThrowingDiagnostic : public std::streambuf {
public:
    int writes = 0;
    bool saw_prefix = false;

protected:
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        ++writes;
        saw_prefix = std::string_view(data, static_cast<std::size_t>(size)) == diagnostic_prefix;
        throw DiagnosticWriteFailure{};
    }
};

class RedirectDiagnostic {
public:
    explicit RedirectDiagnostic(std::streambuf* sink)
        : previous_(std::cerr.rdbuf(sink)), exceptions_(std::cerr.exceptions()) {
        std::cerr.exceptions(std::ios::badbit);
    }
    RedirectDiagnostic(const RedirectDiagnostic&) = delete;
    RedirectDiagnostic& operator=(const RedirectDiagnostic&) = delete;
    ~RedirectDiagnostic() {
        std::cerr.exceptions(std::ios::goodbit);
        std::cerr.rdbuf(previous_);
        std::cerr.exceptions(exceptions_);
    }

private:
    std::streambuf* previous_;
    std::ios::iostate exceptions_;
};

pid_t wait_for_child(int options) {
    int status = 0;
    pid_t result;
    do {
        result = waitpid(-1, &status, options);
    } while (result == -1 && errno == EINTR);
    return result;
}

bool observe(bool throw_on_write) {
    readers = {-1, -1};
    poll_calls = 0;
    std::ostringstream errors;
    ThrowingDiagnostic failing_sink;
    auto* sink = throw_on_write ? static_cast<std::streambuf*>(&failing_sink) : errors.rdbuf();
    bool original_exception = false;
    bool unexpected_exception = false;
    {
        RedirectDiagnostic redirect(sink);
        try {
            Neurodeck::ExecCommand{}.run({"exec", "/bin/true"});
        } catch (const DiagnosticWriteFailure&) {
            original_exception = true;
        } catch (...) {
            unexpected_exception = true;
        }
    }

    int open_readers = 0;
    int closed_readers = 0;
    for (const int fd : readers) {
        if (fd < 0) continue;
        if (fcntl(fd, F_GETFD) >= 0) {
            ++open_readers;
            close(fd);
        } else if (errno == EBADF) {
            ++closed_readers;
        }
    }

    // This standalone process launches only the finite /bin/true child.
    // WNOHANG distinguishes a running or unreaped child from ECHILD.
    const pid_t observed = wait_for_child(WNOHANG);
    const bool no_child = observed == -1 && errno == ECHILD;
    const bool child_left = observed >= 0;
    const bool probe_reaped_child = observed > 0 || (observed == 0 && wait_for_child(0) > 0);
    const bool clean_after_probe = wait_for_child(WNOHANG) == -1 && errno == ECHILD;
    const bool diagnostic_matches =
        errors.str() == std::string(diagnostic_prefix) + std::strerror(EIO) + "\n";
    std::cout << (throw_on_write ? "throwing" : "control")
              << " poll_calls=" << poll_calls << " exact_diagnostic=" << diagnostic_matches
              << " diagnostic_writes=" << failing_sink.writes
              << " diagnostic_prefix=" << failing_sink.saw_prefix
              << " original_exception=" << original_exception
              << " unexpected_exception=" << unexpected_exception
              << " read_fds_open=" << open_readers << " read_fds_closed=" << closed_readers
              << " executor_left_child=" << child_left
              << " probe_reaped_child=" << probe_reaped_child
              << " clean_after_probe=" << clean_after_probe << '\n';

    if (poll_calls != 1 || readers[0] == readers[1] || unexpected_exception || !clean_after_probe) return false;
    if (throw_on_write) {
        return failing_sink.writes == 1 && failing_sink.saw_prefix && original_exception &&
               open_readers == 2 && child_left && probe_reaped_child;
    }
    return diagnostic_matches && !original_exception && closed_readers == 2 && no_child;
}

} // namespace

extern "C" int __wrap_poll(pollfd* fds, nfds_t count, int timeout) {
    ++poll_calls;
    if (count == readers.size() && timeout == -1) {
        readers = {fds[0].fd, fds[1].fd};
    }
    errno = EIO;
    return -1;
}

int main() {
    const bool control_matches = observe(false);
    const bool throwing_matches = observe(true);
    return control_matches && throwing_matches ? 0 : 1;
}
