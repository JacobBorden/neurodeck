#include "exec_session.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <optional>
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
std::array<int, 2> close_calls{};
int poll_calls = 0;
bool drain_first = false;

// A successful stream write may change errno before the error text is formatted.
class ClobberErrno : public std::stringbuf {
protected:
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        const auto written = std::stringbuf::xsputn(data, size);
        errno = ERANGE;
        return written;
    }
};

struct DiagnosticWriteFailure { const std::streambuf* source; };

class ThrowingDiagnostic : public std::streambuf {
public:
    explicit ThrowingDiagnostic(bool accept_prefix) : accept_prefix_(accept_prefix) {}
    int writes = 0;
    bool saw_prefix = false;

protected:
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        ++writes;
        if (writes == 1) {
            saw_prefix = std::string_view(data, static_cast<std::size_t>(size)) == diagnostic_prefix;
            if (accept_prefix_) return size;
        }
        errno = ERANGE;
        throw DiagnosticWriteFailure{this};
    }

private:
    bool accept_prefix_;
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

enum class Scenario { control, session_control, standalone_throw, session_throw, session_after_eof,
                      session_discard };

bool observe(Scenario scenario) {
    const bool throw_on_write = scenario != Scenario::control && scenario != Scenario::session_control;
    const bool partial = scenario == Scenario::session_after_eof;
    const bool use_session = scenario != Scenario::control && scenario != Scenario::standalone_throw;
    const bool discard = scenario == Scenario::session_discard;
    Neurodeck::ExecSession session;
    close_calls = {};
    drain_first = partial;
    readers = {-1, -1};
    poll_calls = 0;
    ClobberErrno errors;
    ThrowingDiagnostic failing_sink(partial);
    std::optional<Neurodeck::ExecSession::PollFailure> failure;
    auto* sink = throw_on_write ? static_cast<std::streambuf*>(&failing_sink) : &errors;
    bool isolated = true;
    bool original_exception = false;
    bool unexpected_exception = false;
    {
        RedirectDiagnostic redirect(sink);
        try {
            if (use_session) {
                Neurodeck::SessionExecCommand{session}.run({"exec", "/bin/true"});
            } else {
                Neurodeck::ExecCommand{}.run({"exec", "/bin/true"});
            }
        } catch (const DiagnosticWriteFailure& thrown) {
            original_exception = thrown.source == &failing_sink;
            isolated = !Neurodeck::ExecSession{}.take_poll_failure();
            if (!discard) failure = session.take_poll_failure();
        } catch (...) {
            unexpected_exception = true;
        }
    }

    if (discard) {
        // An unconsumed record must expire even on a pre-launch return.
        ClobberErrno usage;
        RedirectDiagnostic redirect(&usage);
        Neurodeck::SessionExecCommand{session}.run({"exec"});
    }
    const bool empty_record = !session.take_poll_failure();
    const bool closed_once = close_calls[0] == 1 && close_calls[1] == 1;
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

    // This isolated probe launches only /bin/true. Observe its exit without
    // consuming it, then check the session's exact PID and one-time retirement.
    bool session_ok = false;
    if (use_session && session.has_pending_children()) {
        siginfo_t info{};
        int result;
        do {
            result = waitid(P_ALL, 0, &info, WEXITED | WNOWAIT);
        } while (result == -1 && errno == EINTR);
        const auto receipts = session.collect();
        using Outcome = Neurodeck::ExecSession::Outcome;
        session_ok = result == 0 && info.si_pid > 0 && receipts[0].pid == info.si_pid &&
                     receipts[0].outcome == Outcome::reaped && WIFEXITED(receipts[0].status) &&
                     WEXITSTATUS(receipts[0].status) == 0 && receipts[1].outcome == Outcome::none &&
                     !session.has_pending_children();
        if (!discard) {
            session_ok = session_ok && failure && failure->pid == info.si_pid &&
                         failure->error == (partial ? ENOMEM : EIO);
        }
        for (const auto& receipt : session.shutdown()) {
            if (receipt.outcome != Outcome::none) session_ok = false;
        }
    }

    // Test-only cleanup for the standalone API or a missed session reap.
    // WNOHANG distinguishes a running or unreaped child from ECHILD.
    const pid_t observed = wait_for_child(WNOHANG);
    const bool no_child = observed == -1 && errno == ECHILD;
    const bool child_left = observed >= 0;
    const bool probe_reaped_child = observed > 0 || (observed == 0 && wait_for_child(0) > 0);
    const bool clean_after_probe = wait_for_child(WNOHANG) == -1 && errno == ECHILD;
    const bool diagnostic_matches =
        errors.str() == std::string(diagnostic_prefix) + std::strerror(EIO) + "\n";
    std::cout << (throw_on_write ? "throwing" : "control")
              << " session=" << use_session << " partial=" << partial
              << " closed_once=" << closed_once << " session_reaped=" << session_ok
              << " saved_errno=" << (failure ? failure->error : 0)
              << " isolated=" << isolated << " record_empty=" << empty_record << " discard=" << discard
              << " poll_calls=" << poll_calls << " exact_diagnostic=" << diagnostic_matches
              << " diagnostic_writes=" << failing_sink.writes
              << " diagnostic_prefix=" << failing_sink.saw_prefix
              << " original_exception=" << original_exception
              << " unexpected_exception=" << unexpected_exception
              << " read_fds_open=" << open_readers << " read_fds_closed=" << closed_readers
              << " executor_left_child=" << child_left
              << " probe_reaped_child=" << probe_reaped_child
              << " clean_after_probe=" << clean_after_probe << '\n';

    if (poll_calls != (partial ? 2 : 1) || readers[0] == readers[1] || unexpected_exception ||
        !isolated || !empty_record || !closed_once || closed_readers != 2 || !clean_after_probe) return false;
    if (throw_on_write) {
        return failing_sink.writes == (partial ? 2 : 1) && failing_sink.saw_prefix && original_exception &&
               (use_session ? session_ok && no_child : child_left && probe_reaped_child);
    }
    return diagnostic_matches && !original_exception && no_child && !session.has_pending_children();
}

} // namespace

extern "C" int __real_close(int fd);

extern "C" int __wrap_close(int fd) {
    for (std::size_t i = 0; i < readers.size(); ++i) {
        if (fd >= 0 && fd == readers[i]) ++close_calls[i];
    }
    return __real_close(fd);
}

extern "C" int __wrap_poll(pollfd* fds, nfds_t count, int timeout) {
    ++poll_calls;
    if (poll_calls == 1 && count == readers.size() && timeout == -1) {
        readers = {fds[0].fd, fds[1].fd};
        if (drain_first) {
            // The real read sees EOF when /bin/true closes stdout.
            fds[0].revents = POLLHUP;
            return 1;
        }
    }
    errno = drain_first ? ENOMEM : EIO;
    return -1;
}

int main() {
    const bool control_matches = observe(Scenario::control);
    const bool session_control = observe(Scenario::session_control);
    const bool throwing_matches = observe(Scenario::standalone_throw);
    const bool session_matches = observe(Scenario::session_throw);
    const bool partial_matches = observe(Scenario::session_after_eof);
    const bool discard_matches = observe(Scenario::session_discard);
    return control_matches && session_control && throwing_matches && session_matches &&
           partial_matches && discard_matches ? 0 : 1;
}
