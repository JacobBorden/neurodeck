#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>
#include <memory> // For std::unique_ptr, if not already via other headers
#include <sys/stat.h>
#include <sys/wait.h>
#include <cstdio>
#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#ifdef __linux__
#include <cerrno>
#include <chrono>
#include <future>
#include <new>
#include <system_error>
#include <poll.h>
#include <termios.h>
#endif
#include "command.hpp"
#include "exec_session.hpp"
#include "tokenize.hpp"
#include "command_registry.hpp" // Include the new CommandRegistry header

// The build_registry() function declaration is removed as command management
// is now handled by the CommandRegistry class.

// Helper function to check for executable
bool is_executable(const std::string& path) {
    struct stat sb;
    return stat(path.c_str(), &sb) == 0 && S_ISREG(sb.st_mode) &&
           (sb.st_mode & S_IXUSR || sb.st_mode & S_IXGRP || sb.st_mode & S_IXOTH);
}

// Keep the shutdown summary independent of the command's C++ stream state.
static void report_children(const Neurodeck::ExecSession::Receipts& receipts,
                            std::FILE* output = stderr) {
    using Outcome = Neurodeck::ExecSession::Outcome;
    for (const auto& receipt : receipts) {
        const auto pid = static_cast<long>(receipt.pid);
        switch (receipt.outcome) {
        case Outcome::none:
            break;
        case Outcome::pending:
            std::fprintf(output, "exec: child %ld pending at exit\n", pid);
            break;
        case Outcome::lost:
            std::fprintf(output, "exec: child %ld no longer waitable\n", pid);
            break;
        case Outcome::reaped:
            if (WIFEXITED(receipt.status)) {
                std::fprintf(output, "exec: child %ld exited with status %d\n",
                             pid, WEXITSTATUS(receipt.status));
            } else if (WIFSIGNALED(receipt.status)) {
                std::fprintf(output, "exec: child %ld killed by signal %d\n",
                             pid, WTERMSIG(receipt.status));
            }
            break;
        }
    }
}

#ifdef __linux__
constexpr int scan_interval_ms = 50;

#ifdef NEURODECK_SHELL_EXIT_PROBE
void inject_reader_startup_error();
#endif

static bool read_pipe_line(Neurodeck::ExecSession& session, std::string& input) {
    // A descriptor poll cannot see lines already buffered by std::cin.
    // Only the read moves off the dispatcher. Join it before any dispatch
    // (including fork), even if the last child retires during the read.
    auto read = [&input] { return static_cast<bool>(std::getline(std::cin, input)); };
    std::future<bool> line;
    try {
#ifdef NEURODECK_SHELL_EXIT_PROBE
        inject_reader_startup_error();
#endif
        line = std::async(std::launch::async, read);
    } catch (const std::system_error&) {
        return read();
    } catch (const std::bad_alloc&) {
        return read();
    }
    while (session.has_pending_children() &&
           line.wait_for(std::chrono::milliseconds(scan_interval_ms)) == std::future_status::timeout) {
        report_children(session.collect());
    }
    return line.get();
}

// Linux canonical terminals provide one line per read.
static void collect_at_terminal(Neurodeck::ExecSession& session) {
    termios mode{};
    if (tcgetattr(STDIN_FILENO, &mode) != 0 || !(mode.c_lflag & ICANON)) return;

    std::cout.flush();
    pollfd input{STDIN_FILENO, POLLIN, 0};
    do {
        const int ready = poll(&input, 1, scan_interval_ms);
        // Leave input, hangup and terminal errors to the usual getline path.
        if (ready > 0 || (ready < 0 && errno != EINTR)) return;
        report_children(session.collect());
    } while (session.has_pending_children());
}
#endif

static bool read_command(Neurodeck::ExecSession& session, std::string& input) {
#ifdef __linux__
    if (session.has_pending_children() && std::cin.good()) {
        struct stat info{};
        if (fstat(STDIN_FILENO, &info) == 0 && S_ISFIFO(info.st_mode)) {
            return read_pipe_line(session, input);
        }
        collect_at_terminal(session);
    }
#else
    (void)session;
#endif
    return static_cast<bool>(std::getline(std::cin, input));
}

/**
 * @brief Main entry point for the Neurodeck shell application.
 * 
 * Initializes the shell environment, sets up command handling through the
 * CommandRegistry, and enters the main input loop to process user commands.
 * The shell continues to run until an 'exit' command is issued or EOF is encountered.
 * @return int Exit status of the application; 0 for normal termination.
 */
int main(){
    // Instantiate the CommandRegistry, which will hold all available commands,
    // managing their lifecycle and providing access for execution.
    Neurodeck::ExecSession session;
    Neurodeck::CommandRegistry registry;

    // Load all standard, built-in commands into the registry.
    // This makes commands like 'ls', 'help', 'exit', etc., available at startup.
    Neurodeck::populate_session_commands(registry, session);

    std::cout << "Welcome to Neurodeck shell! Type 'help' for a list of commands.\n";
    std::string input;

    bool running = true;
    while (running && std::cout << "neurodeck> ") {
        if (!read_command(session, input)) break;
        auto tokens = tokenize(input);
        // Even a blank line may be the only break between blocking reads.
        // Leave explicit exit to the single shutdown scan.
        if (tokens.empty() || tokens.front() != "exit") report_children(session.collect());
        if (tokens.empty()) continue;

        const std::string& command_or_path = tokens.front();

        if (std::filesystem::exists(command_or_path)) {
            if (command_or_path.length() > 4 && command_or_path.substr(command_or_path.length() - 4) == ".lua") {
                std::string lua_exec_cmd = "lua " + input;
                int ret = system(lua_exec_cmd.c_str());
                if (ret != 0) {
                    // Consider adding more specific error handling based on ret
                    std::cerr << "Error executing Lua script: " << command_or_path << std::endl;
                }
                continue;
            } else if (is_executable(command_or_path)) {
                // Ensure the input string is used for system() to pass arguments correctly
                int ret = system(input.c_str());
                if (ret != 0) {
                    // Consider adding more specific error handling based on ret
                    std::cerr << "Error executing: " << command_or_path << std::endl;
                }
                continue;
            }
        }

        // Retrieve the command from the registry based on the first token (command name).
        Neurodeck::Command* command = registry.get_command(command_or_path);
        
        if(command != nullptr){ // Check if the command exists in the registry
            // Special handling for 'exit' command to control the main loop's 'running' state.
            // This ensures the loop terminates correctly when 'exit' is entered.
            if(command->name() == "exit") { 
                running = false;
                // The ExitCommand's run() method might also perform cleanup or print messages.
            }
            try {
                command->run(tokens);
            } catch (...) {
                const auto failure = session.take_poll_failure();
                if (!failure) throw;

                // Settle ownership before any more I/O. The diagnostic may
                // have partially reached stderr, so leave that stream alone.
                const auto receipts = session.shutdown();
                std::fprintf(stdout, "\nexec: child %ld poll failed (errno %d), diagnostic failed\n",
                             static_cast<long>(failure->pid), failure->error);
                report_children(receipts, stdout);
                return EXIT_FAILURE;
            }
        } else {
            // If the command is not found, inform the user and suggest 'help'.
            std::cout << "Unknown command: " << tokens[0] << ". Type 'help' for a list of commands.\n";
        }
    }

    report_children(session.shutdown());

    // Check if the loop exited due to EOF or an error other than explicit 'exit' command
    if (std::cin.eof()) {
        // If EOF is reached (e.g., Ctrl+D), print a newline for cleaner terminal output
        std::cout << std::endl; 
    }
    
    std::cout << "Exiting Neurodeck shell. Goodbye!\n";
    return 0;
}