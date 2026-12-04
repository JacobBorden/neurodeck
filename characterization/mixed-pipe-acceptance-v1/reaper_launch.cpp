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
} // namespace

int main(int argc, char** argv) {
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
