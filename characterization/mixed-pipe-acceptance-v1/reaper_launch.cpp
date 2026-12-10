#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr char self[] = "/proc/self/exe";
constexpr char gated[] = "--gated-fixture";
constexpr char launch[] = "--exec-fixture";
constexpr char pool[] = "--pool-fixture";

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

pid_t spawn_with_stream(char* const args[], int source, int destination) {
    posix_spawn_file_actions_t actions;
    require(posix_spawn_file_actions_init(&actions) == 0, "file actions init");
    require(posix_spawn_file_actions_adddup2(&actions, source, destination) == 0, "dup2 action");
    pid_t pid = -1;
    const int error = posix_spawn(&pid, self, &actions, nullptr, args, environ);
    require(posix_spawn_file_actions_destroy(&actions) == 0, "file actions destroy");
    require(error == 0 && pid > 0, "spawn fixture");
    return pid;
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

int collect(pid_t pid) {
    int status = 0;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result == -1 && errno == EINTR);
    require(result == pid && WIFEXITED(status), "collect exact child exit");
    return WEXITSTATUS(status);
}

void check_launch(char* target, int stream, int expected_status, const std::string& expected_output) {
    int output[2];
    require(pipe2(output, O_CLOEXEC) == 0, "capture pipe");
    char* args[] = {const_cast<char*>(self), const_cast<char*>(launch), target, nullptr};
    const pid_t pid = spawn_with_stream(args, output[1], stream);
    close(output[1]);
    const std::string observed = capture(output[0]);
    close(output[0]);
    require(collect(pid) == expected_status, "later launch exit status");
    require(observed == expected_output, "later launch output");
}

enum class SlotState { free, reserved, pending };

// A fixture for the deferred exact-reap path. Only the foreground publishes
// PIDs, and only the worker reads pending records and charges their outcomes.
struct Slot {
    std::atomic<SlotState> state{SlotState::free};
    pid_t pid = -1;
    std::atomic<bool> observed_live{false};
};

static_assert(std::atomic<SlotState>::is_always_lock_free);

struct TerminalRecord {
    pid_t pid = -1;
    int status = 0;
};

struct PoolFixture {
    std::array<Slot, 2> slots;
    std::array<TerminalRecord, 3> records;
    std::atomic<std::size_t> consumed{0};
    std::atomic<bool> stop{false};
    int setups = 0;
    int spawns = 0;

    Slot* reserve() {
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

    void reap() {
        while (!stop.load(std::memory_order_acquire)) {
            for (auto& slot : slots) {
                if (slot.state.load(std::memory_order_acquire) != SlotState::pending) continue;
                int status = 0;
                const pid_t result = waitpid(slot.pid, &status, WNOHANG);
                if (result == 0) {
                    slot.observed_live.store(true, std::memory_order_release);
                    continue;
                }
                if (result == -1 && errno == EINTR) continue;
                require(result == slot.pid, "pool worker must reap the exact pending PID once");
                const auto index = consumed.load(std::memory_order_relaxed);
                require(index < records.size(), "fixture trace capacity");
                records[index] = {result, status};
                consumed.store(index + 1, std::memory_order_release);
                slot.state.store(SlotState::free, std::memory_order_release);
            }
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
    require(record.pid == pid && WIFEXITED(record.status) && WEXITSTATUS(record.status) == 19,
            "terminal trace must contain the exact child and exit status");
}

void check_refusal(PoolFixture& fixture, int accepted) {
    int refused_gate = -1;
    require(fixture.launch_gated(refused_gate) == nullptr, "full pool must refuse launch");
    require(refused_gate == -1 && fixture.setups == accepted && fixture.spawns == accepted,
            "refusal must precede resource setup and spawn");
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
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], pool) == 0) {
        check_pool();
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], gated) == 0) {
        char byte = 0;
        return read(STDIN_FILENO, &byte, 1) == 1 && byte == 'x' ? 19 : 1;
    }
    if (argc == 3 && std::strcmp(argv[1], launch) == 0) {
        execvp(argv[2], argv + 2);
        const int error = errno;
        std::cerr << "Failed to execute command '" << argv[2] << "': " << std::strerror(error) << '\n';
        return EXIT_FAILURE;
    }
    require(argc == 3, "supply an absent absolute path and executable shebang-free text file");

    int gate[2];
    require(pipe2(gate, O_CLOEXEC) == 0, "gate pipe");
    char* args[] = {argv[0], const_cast<char*>(gated), nullptr};
    const pid_t earlier = spawn_with_stream(args, gate[0], STDIN_FILENO);
    close(gate[0]);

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

    const std::string missing = "Failed to execute command '" + std::string(argv[1]) +
        "': " + std::strerror(ENOENT) + "\n";
    check_launch(argv[1], STDERR_FILENO, EXIT_FAILURE, missing);
    check_launch(argv[2], STDOUT_FILENO, 23, "shell fallback\n");

    require(write(gate[1], "x", 1) == 1, "release earlier child");
    close(gate[1]);
    reaper.join();
    require(WIFEXITED(earlier_status) && WEXITSTATUS(earlier_status) == 19, "earlier exit status");
    require(waitpid(earlier, nullptr, WNOHANG) == -1 && errno == ECHILD, "earlier child was reaped");
    std::cout << "Later ENOENT diagnostic, ENOEXEC fallback, and idle exact-PID reap matched\n";
}
