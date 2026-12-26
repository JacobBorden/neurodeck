#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr char self[] = "/proc/self/exe";
constexpr char sibling[] = "--sibling-fixture";
constexpr char gated[] = "--gated-fixture";
constexpr char launch[] = "--exec-fixture";
constexpr char startup[] = "--startup-fixture";
constexpr char startup_timeout[] = "--startup-timeout-fixture";
constexpr char startup_cancel[] = "--startup-cancel-fixture";
constexpr char closed_stdio[] = "--closed-stdio-fixture";
constexpr char dual_capture[] = "--dual-capture-fixture";
constexpr char dual_target[] = "--dual-target";
constexpr char stdio_target[] = "--stdio-target";
constexpr char stall_before[] = "--stall-before-ack";
constexpr char stall_after[] = "--stall-after-ack";
constexpr char no_ack[] = "--no-ack";
constexpr char wrong_ack[] = "--wrong-ack";
constexpr char extra_ack[] = "--extra-ack";
constexpr char pool[] = "--pool-fixture";
constexpr char wait_errors[] = "--wait-errors-fixture";
constexpr char shutdown_mode[] = "--shutdown-fixture";

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

struct DescriptorPair {
    int ends[2] = {-1, -1};

    DescriptorPair() = default;
    DescriptorPair(const DescriptorPair&) = delete;
    DescriptorPair& operator=(const DescriptorPair&) = delete;

    void close_end(int index) {
        require(close(ends[index]) == 0, "close descriptor");
        ends[index] = -1;
    }

    // A spawn action targeting a standard stream must not clobber either end.
    void move_above_stdio() {
        for (int& fd : ends) {
            if (fd > STDERR_FILENO) continue;
            const int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            require(moved >= 0, "relocate internal descriptor");
            require(close(fd) == 0, "release standard descriptor number");
            fd = moved;
        }
    }

    ~DescriptorPair() {
        for (int fd : ends) {
            if (fd >= 0) close(fd);
        }
    }
};

struct SpawnResult {
    pid_t pid;
    int error;
};

struct Mapping {
    int source;
    int destination;
};

SpawnResult spawn_image(const char* image, char* const args[], std::initializer_list<Mapping> streams,
                        const DescriptorPair* ack = nullptr) {
    posix_spawn_file_actions_t actions;
    require(posix_spawn_file_actions_init(&actions) == 0, "file actions init");
    for (const auto& stream : streams) {
        require(posix_spawn_file_actions_adddup2(&actions, stream.source, stream.destination) == 0, "dup2 action");
    }
    if (ack) {
        // Reuse the pipe's read descriptor in the helper. The original
        // writer stays close-on-exec and no ambient descriptor is replaced.
        require(posix_spawn_file_actions_adddup2(&actions, ack->ends[1], ack->ends[0]) == 0, "ack action");
    }
    pid_t pid = -1;
    const int error = posix_spawn(&pid, image, &actions, nullptr, args, environ);
    require(posix_spawn_file_actions_destroy(&actions) == 0, "file actions destroy");
    return {error == 0 ? pid : -1, error};
}

pid_t spawn_with_stream(char* const args[], int source, int destination) {
    const auto child = spawn_image(self, args, {{source, destination}});
    require(child.error == 0 && child.pid > 0, "spawn fixture");
    return child.pid;
}

std::string capture(int fd) {
    std::string result;
    char buffer[256];
    for (;;) {
        const ssize_t size = read(fd, buffer, sizeof(buffer));
        if (size == 0) return result;
        if (size == -1 && errno == EINTR) continue;
        require(size > 0, "capturing fixture output");
        result.append(buffer, static_cast<std::size_t>(size));
    }
}

int collect_status(pid_t pid) {
    int status = 0;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result == -1 && errno == EINTR);
    require(result == pid && WIFEXITED(status), "collect exact child exit");
    return status;
}

int collect(pid_t pid) {
    return WEXITSTATUS(collect_status(pid));
}

// Leave a real exit available to catch a wait-any call even on the first scan.
pid_t waitable_sibling() {
    char* args[] = {const_cast<char*>(self), const_cast<char*>(sibling), nullptr};
    const auto child = spawn_image(self, args, {});
    require(child.error == 0 && child.pid > 0, "spawn unrelated child");
    siginfo_t info{};
    int result;
    do {
        result = waitid(P_PID, static_cast<id_t>(child.pid), &info, WEXITED | WNOWAIT);
    } while (result == -1 && errno == EINTR);
    require(result == 0 && info.si_pid == child.pid && info.si_code == CLD_EXITED && info.si_status == 41,
            "unrelated child must have a waitable exit before the first scan");
    return child.pid;
}

using Clock = std::chrono::steady_clock;
enum class Startup { spawn_error, missing, malformed, ready, timed_out, cancelled };

struct LaunchResult {
    SpawnResult child;
    Startup startup;
};

Startup read_startup(int fd, Clock::time_point deadline, int cancel_fd = -1) {
    // Require a single '+' and EOF. A valid prefix alone is insufficient.
    Startup state = Startup::missing;
    for (;;) {
        // Neither an interruption nor a partial frame renews the budget.
        const auto now = Clock::now();
        if (now >= deadline) return Startup::timed_out;
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
        // A borrowed one-shot pipe stays readable once cancellation is requested.
        // poll ignores the negative descriptor in non-cancellable calls.
        pollfd readers[] = {{fd, POLLIN, 0}, {cancel_fd, POLLIN, 0}};
        const int result = poll(readers, 2, static_cast<int>(remaining.count()));
        if (result == -1 && errno == EINTR) continue;
        require(result >= 0, "poll startup acknowledgement");
        if (result == 0 || Clock::now() >= deadline) return Startup::timed_out;

        // Until the deadline, a simultaneous request takes priority over the frame.
        if (readers[1].revents & POLLIN) return Startup::cancelled;
        require(readers[1].revents == 0, "unexpected cancellation pipe event");

        // POLLHUP can arrive with the last byte still buffered.
        char byte = 0;
        const ssize_t count = read(fd, &byte, 1);
        if (count == -1 && (errno == EINTR || errno == EAGAIN)) continue;
        if (count == 0) return state;
        require(count == 1, "read startup acknowledgement");
        state = state == Startup::missing && byte == '+' ? Startup::ready : Startup::malformed;
    }
}

SpawnResult spawn_helper(DescriptorPair& ack, const char* image, const char* mode, char* target,
                         std::initializer_list<Mapping> streams, char* option = nullptr, char* script = nullptr) {
    require(pipe2(ack.ends, O_CLOEXEC | O_NONBLOCK) == 0, "startup pipe");
    ack.move_above_stdio();
    auto descriptor = std::to_string(ack.ends[0]);
    char* args[] = {const_cast<char*>(image), const_cast<char*>(mode), descriptor.data(),
                    target, option, script, nullptr};
    const auto child = spawn_image(image, args, streams, &ack);
    ack.close_end(1);
    return child;
}

LaunchResult launch_helper(const char* image, const char* mode, char* target,
                           std::initializer_list<Mapping> streams, char* option = nullptr, char* script = nullptr) {
    DescriptorPair ack;
    const auto child = spawn_helper(ack, image, mode, target, streams, option, script);
    if (child.error) return {child, Startup::spawn_error};
    require(child.pid > 0, "spawned helper PID");
    return {child, read_startup(ack.ends[0], Clock::now() + std::chrono::seconds(3))};
}

bool wait_at_startup_gate() {
    char release = 0;
    return write(STDIN_FILENO, "g", 1) == 1 && read(STDIN_FILENO, &release, 1) == 1 && release == 'x';
}

int run_helper(char** argv) {
    int fd = -1;
    const char* end = argv[2] + std::strlen(argv[2]);
    const auto parsed = std::from_chars(argv[2], end, fd);
    if (parsed.ec != std::errc{} || parsed.ptr != end || fd <= STDERR_FILENO ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) return 127;

    const std::string_view mode = argv[1];
    if (mode == no_ack) return 127;
    if (mode == stall_before && !wait_at_startup_gate()) return 127;
    std::string_view frame = "+";
    if (mode == wrong_ack) frame = "?";
    if (mode == extra_ack) frame = "++";
    ssize_t sent;
    do {
        sent = write(fd, frame.data(), frame.size());
    } while (sent == -1 && errno == EINTR);
    if (sent != static_cast<ssize_t>(frame.size())) return 127;
    if (mode == stall_after && !wait_at_startup_gate()) return 127;
    if (mode == stall_before || mode == stall_after) return 19;
    if (mode != launch) return 127;

    execvp(argv[3], argv + 3);
    const int error = errno;
    close(fd);
    std::cerr << "Failed to execute command '" << argv[3] << "': " << std::strerror(error) << '\n';
    return EXIT_FAILURE;
}

void check_startup() {
    DescriptorPair gate;
    require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, gate.ends) == 0, "target gate");
    char shell[] = "/bin/sh";
    char option[] = "-c";
    char script[] = "read -r line && [ \"$line\" = go ] && echo \"$$\" >&0 && exit 127";

    const auto failed = launch_helper("/proc/self/neurodeck-missing", launch, shell, {{gate.ends[0], STDIN_FILENO}});
    if (failed.child.error) {
        require(failed.startup == Startup::spawn_error && failed.child.error == ENOENT &&
                    failed.child.pid == -1, "missing helper must preserve spawn error");
    } else {
        // Some spawn implementations report image setup failure in the child.
        require(collect(failed.child.pid) == 127 && failed.startup == Startup::missing,
                "missing helper image must not count as a target exit");
    }

    const auto check_failure = [&](const char* mode, Startup expected) {
        const auto result = launch_helper(self, mode, shell, {{gate.ends[0], STDIN_FILENO}});
        require(result.child.pid > 0 && collect(result.child.pid) == 127, "helper setup exit");
        require(result.startup == expected, "incorrect startup failure classification");
    };
    check_failure(no_ack, Startup::missing);
    check_failure(wrong_ack, Startup::malformed);
    check_failure(extra_ack, Startup::malformed);

    const auto ready = launch_helper(self, launch, shell, {{gate.ends[0], STDIN_FILENO}}, option, script);
    gate.close_end(0);
    require(ready.startup == Startup::ready, "expected helper acknowledgement");
    require(waitpid(ready.child.pid, nullptr, WNOHANG) == 0, "target must remain live after startup EOF");
    require(write(gate.ends[1], "go\n", 3) == 3, "release target");
    require(capture(gate.ends[1]) == std::to_string(ready.child.pid) + "\n", "target must report spawned PID");
    require(collect(ready.child.pid) == 127, "preserve ordinary target exit 127");
    std::cout << "Spawn error, missing and malformed acknowledgements, live target EOF and exit 127 matched\n";
}

void check_stdio(std::string_view closed, int mapped = -1) {
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        const bool absent = fd != mapped && closed.find(static_cast<char>('0' + fd)) != std::string_view::npos;
        const int flags = fcntl(fd, F_GETFD);
        require(absent ? flags == -1 && errno == EBADF : flags >= 0, "unexpected standard descriptor state");
    }
}

int run_stdio_target(const char* closed, int stream) {
    check_stdio(closed, stream);
    char byte = 0;
    require(read(stream, &byte, 1) == 1 && byte == 'x', "target gate input");
    const auto reply = std::to_string(getpid());
    require(write(stream, reply.data(), reply.size()) == static_cast<ssize_t>(reply.size()), "target gate reply");
    return 127;
}

std::string payload(int fd, pid_t pid, char marker) {
    const int capacity = fcntl(fd, F_GETPIPE_SZ);
    require(capacity > 0, "capture pipe capacity");
    return std::to_string(pid) + '\0' + std::string(static_cast<std::size_t>(capacity), marker) + '\n';
}

void write_payload(int fd, char marker) {
    const auto bytes = payload(fd, getpid(), marker);
    std::string_view remaining(bytes);
    while (!remaining.empty()) {
        const ssize_t sent = write(fd, remaining.data(), remaining.size());
        if (sent == -1 && errno == EINTR) continue;
        require(sent > 0, "write dual capture payload");
        remaining.remove_prefix(static_cast<std::size_t>(sent));
    }
}

struct CommandResult {
    pid_t pid;
    int status;
    bool acknowledged;
    bool live_at_ack;
    std::string output;
    std::string errors;
};

struct CapturePipes {
    DescriptorPair out, err;

    CapturePipes() {
        for (auto* channel : {&out, &err}) {
            require(pipe2(channel->ends, O_CLOEXEC) == 0, "dual capture pipe");
            channel->move_above_stdio();
        }
    }

    CommandResult run(char* target, char* option = nullptr, char* argument = nullptr) {
        const auto result = launch_helper(self, launch, target,
                                          {{out.ends[1], STDOUT_FILENO}, {err.ends[1], STDERR_FILENO}},
                                          option, argument);
        out.close_end(1);
        err.close_end(1);
        const pid_t pid = result.child.pid;
        require(pid > 0, "spawn dual capture helper");

        // A short command may already have exited. Observe without consuming
        // its status, then drain both pipes even if acknowledgement failed.
        siginfo_t info{};
        int observed;
        do {
            observed = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
        } while (observed == -1 && errno == EINTR);
        auto error_reader = std::async(std::launch::async, capture, err.ends[0]);
        auto output = capture(out.ends[0]);
        auto errors = error_reader.get();
        const int status = collect(pid);
        require(waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD, "capture target already collected");
        require(observed == 0, "observe command at startup");
        return {pid, status, result.startup == Startup::ready, info.si_pid == 0,
                std::move(output), std::move(errors)};
    }
};

void check_dual_capture(char* closed) {
    CapturePipes pipes;
    check_stdio(closed);
    const auto result = pipes.run(const_cast<char*>(self), const_cast<char*>(dual_target), closed);
    check_stdio(closed);
    require(result.acknowledged && result.live_at_ack, "live dual capture target at startup EOF");
    require(result.output == payload(pipes.out.ends[0], result.pid, 'O'), "stdout payload mismatch");
    require(result.errors == payload(pipes.err.ends[0], result.pid, 'E'), "stderr payload mismatch");
    require(result.status == 23, "dual capture exit status");
}

void check_closed_stdio(char* closed) {
    // Each CTest case owns a separate process. Close before allocating either channel.
    for (char digit : std::string_view(closed)) {
        require(digit >= '0' && digit <= '2' && close(digit - '0') == 0, "close standard descriptor");
    }
    for (int stream = STDIN_FILENO; stream <= STDERR_FILENO; ++stream) {
        DescriptorPair gate;
        require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, gate.ends) == 0, "stdio gate");
        gate.move_above_stdio();
        check_stdio(closed);
        // The first digit names the mapped stream, the remaining digits the parent's closed set.
        auto layout = std::to_string(stream) + closed;
        const auto result = launch_helper(self, launch, const_cast<char*>(self), {{gate.ends[0], stream}},
                                          const_cast<char*>(stdio_target), layout.data());
        gate.close_end(0);
        const pid_t pid = result.child.pid;
        require(pid > 0, "spawn stdio helper");
        if (result.startup != Startup::ready) {
            // A broken close-on-exec policy could leak both socket ends into
            // the target. Closing our copy alone would leave its read blocked.
            require(shutdown(gate.ends[1], SHUT_WR) == 0, "stop stdio gate");
            collect_status(pid);
        }
        require(result.startup == Startup::ready, "closed stdio acknowledgement");
        require(waitpid(pid, nullptr, WNOHANG) == 0, "target live at startup EOF");
        const auto sent = send(gate.ends[1], "x", 1, MSG_NOSIGNAL);
        const auto reply = capture(gate.ends[1]);
        const int status = collect(pid);
        check_stdio(closed);
        require(sent == 1, "release stdio target");
        require(reply == std::to_string(pid), "stdio target PID");
        require(status == 127, "stdio target status");
        require(waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD, "stdio target already collected");
    }
    check_dual_capture(closed);
    check_stdio(closed);
}

enum class SlotState { free, reserved, pending, terminal, pending_at_exit };

struct TerminalRecord {
    pid_t pid = -1;
    int status = 0;
    int error = 0;
};

// The worker reads record fields only after acquiring a handoff. The
// dispatcher can replace them only after acquiring a free slot.
struct Slot {
    std::atomic<SlotState> state{SlotState::free};
    pid_t pid = -1;
    int terminal_status = 0;
    std::atomic<bool> observed_live{false};
};

static_assert(std::atomic<SlotState>::is_always_lock_free);

struct PoolFixture {
    std::array<Slot, 2> slots;
    std::array<TerminalRecord, 3> records;
    std::atomic<std::size_t> consumed{0};
    std::atomic<bool> stop{false};
    int setups = 0;
    int spawns = 0;
    bool accepting = true;

    Slot* reserve() {
        if (!accepting) return nullptr;
        for (auto& slot : slots) {
            if (slot.state.load(std::memory_order_relaxed) != SlotState::free) continue;
            auto expected = SlotState::free;
            if (slot.state.compare_exchange_strong(expected, SlotState::reserved,
                                                   std::memory_order_acquire,
                                                   std::memory_order_relaxed)) {
                return &slot;
            }
        }
        return nullptr;
    }

    Slot* launch_gated(int& gate) {
        auto* slot = reserve();
        if (!slot) return nullptr;

        ++setups;
        int pipe_fds[2];
        require(pipe2(pipe_fds, O_CLOEXEC) == 0, "pool gate pipe");
        char* args[] = {const_cast<char*>(self), const_cast<char*>(gated), nullptr};
        slot->pid = spawn_with_stream(args, pipe_fds[0], STDIN_FILENO);
        ++spawns;
        close(pipe_fds[0]);
        gate = pipe_fds[1];
        slot->observed_live.store(false, std::memory_order_relaxed);
        slot->state.store(SlotState::pending, std::memory_order_release);
        return slot;
    }

    void charge(Slot& slot, TerminalRecord record) {
        const auto index = consumed.load(std::memory_order_relaxed);
        require(index < records.size(), "fixture trace capacity");
        records[index] = record;
        consumed.store(index + 1, std::memory_order_release);
        slot.state.store(SlotState::free, std::memory_order_release);
    }

    template <class Wait>
    void scan(Wait wait_exact) {
        for (auto& slot : slots) {
            const auto state = slot.state.load(std::memory_order_acquire);
            if (state == SlotState::terminal) {
                charge(slot, {slot.pid, slot.terminal_status, 0});
                continue;
            }
            if (state != SlotState::pending) continue;

            int status = 0;
            const pid_t result = wait_exact(slot.pid, &status, WNOHANG);
            const int error = result == -1 ? errno : 0;
            if (result == 0) slot.observed_live.store(true, std::memory_order_release);
            if (result == slot.pid) charge(slot, {slot.pid, status, 0});
            if (error == ECHILD) charge(slot, {slot.pid, 0, ECHILD});
        }
    }

    template <class Wait>
    void finish(Wait wait_exact) {
        scan(wait_exact);
        for (auto& slot : slots) {
            const auto state = slot.state.load(std::memory_order_acquire);
            require(state != SlotState::reserved, "foreground must settle before the final scan");
            if (state == SlotState::pending) {
                slot.state.store(SlotState::pending_at_exit, std::memory_order_release);
            }
        }
    }

    void reap() {
        while (!stop.load(std::memory_order_acquire)) {
            scan(waitpid);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
};

template <class Predicate>
void await_observation(Predicate ready, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, message);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void release_gate(int fd) {
    require(write(fd, "x", 1) == 1, "release pool child");
    require(close(fd) == 0, "close pool gate");
}

void check_record(const TerminalRecord& record, pid_t pid) {
    require(record.pid == pid && record.error == 0 && WIFEXITED(record.status) && WEXITSTATUS(record.status) == 19,
            "terminal trace must contain the exact child and exit status");
}

void check_refusal(PoolFixture& fixture, int accepted) {
    int refused_gate = -1;
    require(fixture.launch_gated(refused_gate) == nullptr, "full pool must refuse launch");
    require(refused_gate == -1 && fixture.setups == accepted && fixture.spawns == accepted,
            "refusal must precede resource setup and spawn");
}

void request_cancel(int writer) {
    require(write(writer, "c", 1) == 1, "send startup cancellation");
}

void check_cancel_priority() {
    DescriptorPair cancel;
    require(pipe2(cancel.ends, O_CLOEXEC | O_NONBLOCK) == 0, "cancel priority pipe");
    for (bool requested : {false, true}) {
        DescriptorPair ack;
        require(pipe2(ack.ends, O_CLOEXEC | O_NONBLOCK) == 0, "ready frame pipe");
        require(write(ack.ends[1], "+", 1) == 1, "ready frame");
        ack.close_end(1);
        if (requested) request_cancel(cancel.ends[1]);
        const auto result = read_startup(ack.ends[0], Clock::now() + std::chrono::seconds(3), cancel.ends[0]);
        require(result == (requested ? Startup::cancelled : Startup::ready), "cancellation precedence");
        require(capture(ack.ends[0]) == (requested ? "+" : ""), "cancel before consuming a ready frame");
    }
}

void cancel_stalled_wait(int reader) {
    DescriptorPair cancel;
    require(pipe2(cancel.ends, O_CLOEXEC | O_NONBLOCK) == 0, "startup cancellation pipe");
    std::thread requester([&] {
        // The helper has signalled its gate. Any prefix is already buffered
        // and no more data can arrive until we release the helper.
        await_observation([&] {
            pollfd ack{reader, POLLIN, 0};
            const int result = poll(&ack, 1, 0);
            if (result == -1 && errno == EINTR) return false;
            require(result >= 0, "observe startup prefix");
            return result == 0;
        }, "reader must consume the prefix before cancellation");
        request_cancel(cancel.ends[1]);
    });
    const auto start = Clock::now();
    const auto result = read_startup(reader, start + std::chrono::seconds(3), cancel.ends[0]);
    const auto done = Clock::now();
    requester.join();
    require(result == Startup::cancelled && done < start + std::chrono::seconds(2),
            "cancellation must wake the startup wait before timeout");
}

void check_stalled_startup(Startup expected) {
    PoolFixture fixture;
    struct StalledHelper {
        DescriptorPair gate;
        DescriptorPair ack;
        Slot* slot = nullptr;
        pid_t spawned = -1;
    };
    StalledHelper before, after;
    auto stall = [&](StalledHelper& helper, const char* mode) {
        helper.slot = fixture.reserve();
        require(helper.slot != nullptr, "reserve startup slot");
        ++fixture.setups;
        require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, helper.gate.ends) == 0, "startup gate");
        char target[] = "/bin/false";
        const auto child = spawn_helper(helper.ack, self, mode, target, {{helper.gate.ends[0], STDIN_FILENO}});
        require(child.error == 0 && child.pid > 0, "spawn stalled helper");
        ++fixture.spawns;
        helper.spawned = child.pid;
        helper.slot->pid = child.pid;
        helper.gate.close_end(0);

        // Start the fixture clock only after the helper reaches the selected gate.
        char marker = 0;
        require(read(helper.gate.ends[1], &marker, 1) == 1 && marker == 'g', "helper reached startup gate");
        if (expected == Startup::cancelled) {
            cancel_stalled_wait(helper.ack.ends[0]);
        } else {
            const auto start = Clock::now();
            const auto deadline = start + std::chrono::milliseconds(100);
            const auto result = read_startup(helper.ack.ends[0], deadline);
            const auto done = Clock::now();
            require(result == Startup::timed_out && done >= deadline && done < start + std::chrono::seconds(2),
                    "stalled acknowledgement must time out within the fixture bound");
        }
        helper.slot->state.store(SlotState::pending, std::memory_order_release);
    };
    stall(before, stall_before);
    stall(after, stall_after);
    fixture.scan(waitpid);
    require(before.slot->observed_live.load() && after.slot->observed_live.load() &&
                fixture.consumed.load() == 0, "both stalled helpers must remain live");
    check_refusal(fixture, 2);

    auto retire = [&](StalledHelper& helper, std::size_t index, const char* unread) {
        const pid_t pid = helper.spawned;
        require(helper.slot->pid == pid, "retain the original spawn PID across interrupted startup");
        require(write(helper.gate.ends[1], "x", 1) == 1, "release stalled helper");
        await_observation([&] {
            fixture.scan(waitpid);
            return helper.slot->state.load() == SlotState::free;
        }, "reap stalled helper");
        fixture.scan(waitpid);
        require(fixture.consumed.load() == index + 1, "charge each stalled helper once");
        check_record(fixture.records[index], pid);
        require(waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD, "stalled PID already reaped");
        // Keep the reader alive through retirement so a late byte cannot cause SIGPIPE.
        require(capture(helper.ack.ends[0]) == unread, "unexpected bytes after interrupted startup");
    };
    retire(before, 0, "+");
    require(fixture.reserve() == before.slot && after.slot->state.load() == SlotState::pending,
            "only the retired slot may be reused");
    check_refusal(fixture, 2);
    retire(after, 1, "");
    require(fixture.reserve() == after.slot, "second slot available after retirement");
    // These two test reservations never spawned replacements.
    before.slot->state.store(SlotState::free);
    after.slot->state.store(SlotState::free);
    std::cout << (expected == Startup::cancelled ? "Both startup waits cancelled" : "Both startup deadlines expired")
              << " with live PIDs and exactly one retirement each\n";
}

void check_pool() {
    require(fcntl(STDIN_FILENO, F_GETFD) != -1, "pool fixture needs open stdin");
    PoolFixture fixture;
    int first_gate = -1;
    int second_gate = -1;
    int replacement_gate = -1;
    std::thread worker([&] { fixture.reap(); });
    auto* first = fixture.launch_gated(first_gate);
    auto* second = fixture.launch_gated(second_gate);
    require(first && second && first != second, "fill both slots");
    const pid_t first_pid = first->pid;
    const pid_t second_pid = second->pid;
    await_observation([&] {
        return first->observed_live.load(std::memory_order_acquire) &&
               second->observed_live.load(std::memory_order_acquire);
    }, "worker must observe both gated children live");
    check_refusal(fixture, 2);

    release_gate(first_gate);
    // No launch or foreground child wait occurs while the worker retires this record.
    await_observation([&] {
        return first->state.load(std::memory_order_acquire) == SlotState::free;
    }, "worker must reclaim the first slot while input is idle");
    require(fixture.consumed.load(std::memory_order_acquire) == 1,
            "the worker must charge the outcome before freeing the slot");
    check_record(fixture.records[0], first_pid);
    require(second->state.load(std::memory_order_acquire) == SlotState::pending,
            "the second child must remain pending");
    require(waitpid(first_pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
            "the first child must already have been reaped");

    auto* replacement = fixture.launch_gated(replacement_gate);
    require(replacement == first, "the reclaimed slot must admit exactly one replacement");
    const pid_t replacement_pid = replacement->pid;
    check_refusal(fixture, 3);

    release_gate(second_gate);
    await_observation([&] {
        return second->state.load(std::memory_order_acquire) == SlotState::free;
    }, "worker must reclaim the second slot");
    check_record(fixture.records[1], second_pid);
    release_gate(replacement_gate);
    await_observation([&] {
        return replacement->state.load(std::memory_order_acquire) == SlotState::free;
    }, "worker must reclaim the replacement slot");
    check_record(fixture.records[2], replacement_pid);
    fixture.stop.store(true, std::memory_order_release);
    worker.join();
    require(fixture.consumed.load() == 3 && fixture.spawns == 3,
            "each admitted child must be charged once without replaying a refusal");
    std::cout << "Two capacity refusals, idle terminal accounting, and one slot reuse matched\n";
}
void check_wait_errors() {
    PoolFixture fixture;
    int pending_gate = -1;
    auto* pending = fixture.launch_gated(pending_gate);
    // Collect this second child before exposing its record to the worker.
    auto* terminal = fixture.reserve();
    require(pending && terminal, "reserve pending and terminal slots");
    int gate[2];
    require(pipe2(gate, O_CLOEXEC) == 0, "foreground child gate");
    char* args[] = {const_cast<char*>(self), const_cast<char*>(gated), nullptr};
    terminal->pid = spawn_with_stream(args, gate[0], STDIN_FILENO);
    require(close(gate[0]) == 0, "close foreground read gate");
    release_gate(gate[1]);
    terminal->terminal_status = collect_status(terminal->pid);
    const pid_t pending_pid = pending->pid;
    const pid_t terminal_pid = terminal->pid;
    std::atomic<bool> transient_scans_done{false};
    std::atomic<bool> handoffs_ready{false};
    std::thread worker([&] {
        int calls = 0;
        auto wait_exact = [&](pid_t pid, int* status, int options) -> pid_t {
            require(pid == pending_pid && options == WNOHANG,
                    "worker may wait only on the exact pending PID");
            ++calls;
            if (calls == 2 || calls == 3) {
                errno = calls == 2 ? EINTR : EIO;
                return -1;
            }
            const pid_t result = waitpid(pid, status, options);
            if (calls == 1) require(result == 0, "gated child must still be live");
            else require(calls == 4 && result == -1 && errno == ECHILD,
                         "worker must observe one real ECHILD");
            return result;
        };
        for (int attempt = 1; attempt <= 3; ++attempt) {
            fixture.scan(wait_exact);
            require(calls == attempt && pending->state.load() == SlotState::pending &&
                        fixture.consumed.load() == 0,
                    "zero, EINTR and EIO must each leave the pending slot untouched");
        }
        transient_scans_done.store(true, std::memory_order_release);
        await_observation([&] { return handoffs_ready.load(std::memory_order_acquire); },
                          "foreground handoffs must complete");

        fixture.scan(wait_exact);
        require(calls == 4 && fixture.consumed.load() == 2 &&
                    pending->state.load() == SlotState::free &&
                    terminal->state.load() == SlotState::free,
                "ownership error and foreground terminal result must each free one slot");
        const auto& ownership = fixture.records[0];
        require(ownership.pid == pending_pid && ownership.error == ECHILD && ownership.status == 0,
                "record the exact PID and ownership error without an exit status");
        check_record(fixture.records[1], terminal_pid);
        fixture.scan(wait_exact);
        require(calls == 4 && fixture.consumed.load() == 2, "retired records must not replay");
    });

    await_observation([&] { return transient_scans_done.load(std::memory_order_acquire); },
                      "worker must exercise transient waits");
    // A deliberate second owner consumes the child while the worker is
    // between scans. This negative fixture supplies a real kernel ECHILD.
    release_gate(pending_gate);
    require(collect(pending_pid) == 19, "fixture must consume the pending child's real exit");
    terminal->state.store(SlotState::terminal, std::memory_order_release);
    handoffs_ready.store(true, std::memory_order_release);
    worker.join();
    std::cout << "Transient waits, exact-PID ECHILD, and foreground terminal consumption matched\n";
}

void check_shutdown() {
    PoolFixture fixture;
    int live_gate = -1;
    auto* live = fixture.launch_gated(live_gate);
    auto* terminal = fixture.reserve();
    require(live && terminal, "reserve live and foreground slots");

    int gate[2];
    require(pipe2(gate, O_CLOEXEC) == 0, "shutdown terminal child gate");
    char* args[] = {const_cast<char*>(self), const_cast<char*>(gated), nullptr};
    terminal->pid = spawn_with_stream(args, gate[0], STDIN_FILENO);
    require(close(gate[0]) == 0, "close shutdown terminal read gate");
    const pid_t live_pid = live->pid;
    const pid_t terminal_pid = terminal->pid;

    int waits = 0;
    std::thread worker([&] {
        auto wait_live = [&](pid_t pid, int* status, int options) -> pid_t {
            require(pid == live_pid && options == WNOHANG,
                    "shutdown worker may wait only on the exact live PID without blocking");
            require(++waits <= 2, "one live child wait per worker scan");
            const pid_t result = waitpid(pid, status, options);
            require(result == 0, "live child must stay gated across both scans");
            return result;
        };
        fixture.scan(wait_live);
        // The stop request gates the final scan independently of either child.
        await_observation([&] { return fixture.stop.load(std::memory_order_acquire); },
                          "dispatcher must request the final scan");
        fixture.finish(wait_live);
    });

    await_observation([&] { return live->observed_live.load(std::memory_order_acquire); },
                      "worker must observe the first child live");
    fixture.accepting = false;
    release_gate(gate[1]);
    terminal->terminal_status = collect_status(terminal_pid);
    terminal->state.store(SlotState::terminal, std::memory_order_release);
    fixture.stop.store(true, std::memory_order_release);
    worker.join();

    require(waits == 2 && fixture.consumed.load() == 1 &&
                terminal->state.load() == SlotState::free,
            "final scan must wait once and consume the terminal result once");
    check_record(fixture.records[0], terminal_pid);
    require(live->state.load() == SlotState::pending_at_exit && live->pid == live_pid,
            "shutdown receipt must retain the exact pending PID");
    check_refusal(fixture, 1);

    // Fixture cleanup after the worker is joined and the receipt checked.
    require(waitpid(live_pid, nullptr, WNOHANG) == 0, "pending child must still be live after join");
    release_gate(live_gate);
    require(collect(live_pid) == 19, "fixture must collect the still-owned child");
    std::cout << "Final scan consumed one terminal result and retained the gated PID across join\n";
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], shutdown_mode) == 0) {
        check_shutdown();
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], wait_errors) == 0) {
        check_wait_errors();
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], pool) == 0) {
        check_pool();
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], sibling) == 0) return 41;
    if (argc == 2 && std::strcmp(argv[1], gated) == 0) {
        char byte = 0;
        return read(STDIN_FILENO, &byte, 1) == 1 && byte == 'x' ? 19 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], startup_timeout) == 0) {
        check_stalled_startup(Startup::timed_out);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], startup_cancel) == 0) {
        check_cancel_priority();
        check_stalled_startup(Startup::cancelled);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], dual_capture) == 0) {
        char open_streams[] = "";
        check_dual_capture(open_streams);
        check_stdio(open_streams);
        return EXIT_SUCCESS;
    }
    if (argc == 3 && std::strcmp(argv[1], dual_target) == 0) {
        check_stdio(std::strchr(argv[2], '0') ? "0" : "");
        // Keep both writers open until exit. Either serial read order would block.
        write_payload(STDERR_FILENO, 'E');
        write_payload(STDOUT_FILENO, 'O');
        return 23;
    }
    if (argc == 3 && std::strcmp(argv[1], closed_stdio) == 0) {
        check_closed_stdio(argv[2]);
        return EXIT_SUCCESS;
    }
    if (argc == 3 && std::strcmp(argv[1], stdio_target) == 0) {
        require(argv[2][0] >= '0' && argv[2][0] <= '2', "invalid mapped stream");
        return run_stdio_target(argv[2] + 1, argv[2][0] - '0');
    }
    if (argc == 2 && std::strcmp(argv[1], startup) == 0) {
        check_startup();
        return EXIT_SUCCESS;
    }
    if (argc >= 4 && (std::strcmp(argv[1], launch) == 0 || std::strcmp(argv[1], no_ack) == 0 ||
                      std::strcmp(argv[1], stall_before) == 0 || std::strcmp(argv[1], stall_after) == 0 ||
                      std::strcmp(argv[1], wrong_ack) == 0 || std::strcmp(argv[1], extra_ack) == 0)) {
        return run_helper(argv);
    }
    const bool search = argc == 4 && std::strcmp(argv[1], "--path-fixture") == 0;
    require(search || argc == 3, "supply missing and plain paths or --path-fixture denied hit");
    char* rejected = search ? argv[2] : argv[1];
    char* accepted = search ? argv[3] : argv[2];

    int gate[2];
    require(pipe2(gate, O_CLOEXEC) == 0, "gate pipe");
    char* args[] = {argv[0], const_cast<char*>(gated), nullptr};
    const pid_t earlier = spawn_with_stream(args, gate[0], STDIN_FILENO);
    close(gate[0]);

    const pid_t unrelated = waitable_sibling();
    std::atomic<bool> observed_live{false};
    int earlier_status = 0;
    std::thread reaper([&] {
        for (;;) {
            const pid_t result = waitpid(earlier, &earlier_status, WNOHANG);
            if (result == earlier) return;
            if (result == -1 && errno == EINTR) continue;
            require(result == 0, "reaper exact-PID wait");
            observed_live.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    while (!observed_live.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    const std::string diagnostic = "Failed to execute command '" + std::string(rejected) +
        "': " + std::strerror(search ? EACCES : ENOENT) + "\n";
    // Each temporary closes both readers before the next launch or gate release.
    const auto failed = CapturePipes{}.run(rejected);
    char argument[] = "two words";
    const auto success = CapturePipes{}.run(accepted, search ? argument : nullptr);

    require(write(gate[1], "x", 1) == 1, "release earlier child");
    close(gate[1]);
    reaper.join();
    require(WIFEXITED(earlier_status) && WEXITSTATUS(earlier_status) == 19, "earlier exit status");
    require(waitpid(earlier, nullptr, WNOHANG) == -1 && errno == ECHILD, "earlier child was reaped");
    require(collect(unrelated) == 41, "original owner must recover unrelated exit status");
    require(failed.acknowledged && success.acknowledged, "command helper startup");
    require(failed.status == EXIT_FAILURE, "rejected command exit status");
    require(failed.output.empty(), "rejected command wrote to stdout");
    require(failed.errors == diagnostic, "rejected command diagnostic");
    if (search) {
        require(success.status == 29, "PATH hit exit status");
        require(success.output == "argc=1 arg=two words\n", "PATH hit arguments");
        require(success.errors == "hit pid=" + std::to_string(success.pid) + "\n", "PATH hit stderr PID");
        std::cout << "PATH denial, later executable and idle exact-PID reap matched\n";
    } else {
        require(success.status == 23, "fallback exit status");
        require(success.output == "shell fallback\n", "fallback stdout");
        require(success.errors == "fallback pid=" + std::to_string(success.pid) + "\n", "fallback stderr PID");
        std::cout << "Later ENOENT diagnostic, ENOEXEC fallback, and idle exact-PID reap matched\n";
    }
}
