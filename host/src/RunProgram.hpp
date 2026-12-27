#pragma once
// Running another program directly, without a shell in between.
#include <array>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace usbstress {

// Starts command[0] (searched in PATH) with the rest as its arguments and waits for it. What it writes to stdout and
// stderr is appended to `output`. The wait status as waitpid() gives it (0: it ran and exited with 0), or -1 when it
// could not be started.
inline int runProgram(std::vector<std::string> command,
                      std::string&             output) {
    std::vector<char*> argv;
    argv.reserve(command.size() + 1);
    for(auto& argument : command) { argv.push_back(argument.data()); }
    argv.push_back(nullptr);

    std::array<int, 2> fds{};
    if(::pipe2(fds.data(), O_CLOEXEC) != 0) { return -1; }
    pid_t                      pid{};
    bool                       started = false;
    posix_spawn_file_actions_t actions{};
    if(::posix_spawn_file_actions_init(&actions) == 0) {
        started = ::posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO) == 0
               && ::posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO) == 0
               && ::posix_spawnp(&pid, argv.front(), &actions, nullptr, argv.data(), environ) == 0;
        ::posix_spawn_file_actions_destroy(&actions);
    }
    ::close(fds[1]);

    std::array<char, 512> chunk{};
    while(started) {
        ssize_t const n = ::read(fds[0], chunk.data(), chunk.size());
        if(n > 0) {
            output.append(chunk.data(), static_cast<std::size_t>(n));
        } else if(n == 0 || errno != EINTR) {
            break;
        }
    }
    ::close(fds[0]);
    if(!started) { return -1; }

    int status = 0;
    while(::waitpid(pid, &status, 0) < 0) {
        if(errno != EINTR) { return -1; }
    }
    return status;
}
}   // namespace usbstress
