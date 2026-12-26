#pragma once

#include "commands/exec_command.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <sys/types.h>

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
    static constexpr std::size_t capacity = 2;
    using Receipts = std::array<Receipt, capacity>;

    // Only between invocations, never during capture or a foreground wait.
    [[nodiscard]] bool has_pending_children() const noexcept {
        return !closed_ && std::any_of(children_.begin(), children_.end(),
                                       [](pid_t pid) { return pid > 0; });
    }
    [[nodiscard]] Receipts collect() noexcept;
    [[nodiscard]] Receipts shutdown() noexcept;

private:
    friend class SessionExecCommand;
    Receipts scan() noexcept;
    std::array<pid_t, capacity> children_{};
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
