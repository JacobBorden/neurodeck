#pragma once

#include "commands/exec_command.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <sys/types.h>
#include <utility>

namespace Neurodeck {

class CommandRegistry;

// One synchronous dispatcher. The shell owns these records for longer than
// the registry, even if a plugin unregisters the built-in command.
class ExecSession {
public:
    ExecSession() = default;
    ExecSession(const ExecSession&) = delete;
    ExecSession& operator=(const ExecSession&) = delete;

    enum class Outcome { none, reaped, lost, pending };
    struct Receipt {
        pid_t pid = 0;
        Outcome outcome = Outcome::none;
        int status = 0;
    };
    struct PollFailure {
        pid_t pid;
        int error;
    };
    static constexpr std::size_t capacity = 2;
    using Receipts = std::array<Receipt, capacity>;

    // Only between invocations, never during capture or a foreground wait.
    [[nodiscard]] bool has_pending_children() const noexcept {
        return !closed_ && std::any_of(children_.begin(), children_.end(),
                                       [](pid_t pid) { return pid > 0; });
    }
    // Only a throw while reporting a terminal poll error sets this record.
    // Take it once in the caller's catch block, before the next session exec.
    [[nodiscard]] std::optional<PollFailure> take_poll_failure() noexcept {
        return std::exchange(poll_failure_, std::nullopt);
    }

    [[nodiscard]] Receipts collect() noexcept;
    [[nodiscard]] Receipts shutdown() noexcept;

private:
    friend class SessionExecCommand;
    Receipts scan() noexcept;
    std::array<pid_t, capacity> children_{};
    std::optional<PollFailure> poll_failure_;
    bool closed_ = false;
};

class SessionExecCommand final : public ExecCommand {
public:
    explicit SessionExecCommand(ExecSession& session) : session_(session) {}
    void run(const std::vector<std::string>& args) override;

private:
    ExecSession& session_;
};

void populate_session_commands(CommandRegistry& registry, ExecSession& session);

} // namespace Neurodeck
