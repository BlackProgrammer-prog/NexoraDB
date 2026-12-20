#include "Installation.h"
#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace nexora::lifecycle {
namespace {
class Process final : public IProcessRunner {
  public:
    ProcessResult run(const fs::path &executable, const std::vector<std::string> &arguments,
                      std::chrono::seconds timeout, size_t limit) override {
#ifdef _WIN32
        (void)executable;
        (void)arguments;
        (void)timeout;
        (void)limit;
        throw Error(ErrorCode::Unsupported, "Managed installer process execution is Linux-only");
#else
        if (!executable.is_absolute() || timeout.count() < 1 || timeout > std::chrono::minutes(30))
            throw Error(ErrorCode::Invalid, "Explicit executable and bounded timeout required");
        std::vector<std::string> storage{executable.string()};
        for (auto &arg : arguments) {
            if (arg.find('\0') != std::string::npos)
                throw Error(ErrorCode::Invalid, "NUL in process argument");
            storage.push_back(arg);
        }
        std::vector<char *> argv;
        for (auto &arg : storage)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        // Ignore PYTHONPATH, PIP_*, UV_*, LD_PRELOAD, proxies and user config.
        std::vector<std::string> environment = {"PATH=/usr/bin:/bin",
                                                "HOME=/nonexistent",
                                                "LANG=C.UTF-8",
                                                "PIP_CONFIG_FILE=/dev/null",
                                                "PIP_DISABLE_PIP_VERSION_CHECK=1",
                                                "UV_NO_CONFIG=1",
                                                "UV_PYTHON_DOWNLOADS=never",
                                                "PYTHONDONTWRITEBYTECODE=1"};
        std::vector<char *> env;
        for (auto &item : environment)
            env.push_back(item.data());
        env.push_back(nullptr);
        int pipefd[2];
        if (pipe2(pipefd, O_CLOEXEC) != 0)
            throw Error(ErrorCode::Io, "Cannot create installer output pipe");
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
        posix_spawn_file_actions_addclose(&actions, pipefd[0]);
        posix_spawn_file_actions_addclose(&actions, pipefd[1]);
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addchdir_np(&actions, "/");
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attr, 0);
        pid_t pid = 0;
        int rc = posix_spawn(&pid, executable.c_str(), &actions, &attr, argv.data(), env.data());
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        close(pipefd[1]);
        if (rc != 0) {
            close(pipefd[0]);
            throw Error(ErrorCode::Io, "Cannot launch installer: " + std::to_string(rc));
        }
        fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
        ProcessResult result;
        auto end = std::chrono::steady_clock::now() + timeout;
        bool done = false, eof = false, overflow = false;
        int status = 0;
        while (!done || !eof) {
            char buffer[16384];
            ssize_t count = read(pipefd[0], buffer, sizeof(buffer));
            if (count > 0) {
                if (result.output.size() + size_t(count) > limit)
                    overflow = true;
                else
                    result.output.append(buffer, count);
            } else if (count == 0)
                eof = true;
            if (!done) {
                auto waited = waitpid(pid, &status, WNOHANG);
                if (waited == pid)
                    done = true;
            }
            if (overflow || std::chrono::steady_clock::now() >= end) {
                // Only this private installer group, never a database process.
                kill(-pid, SIGKILL);
                if (!done)
                    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                    }
                result.timed_out = !overflow;
                close(pipefd[0]);
                if (overflow)
                    throw Error(ErrorCode::Io, "Installer output exceeded limit");
                return result;
            }
            if (!done || !eof) {
                pollfd event{pipefd[0], POLLIN, 0};
                poll(&event, 1, 10);
            }
        }
        close(pipefd[0]);
        result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        return result;
#endif
    }
};
} // namespace
std::shared_ptr<IProcessRunner> process_runner() { return std::make_shared<Process>(); }
void require_process(const ProcessResult &p, const std::string &operation) {
    if (p.timed_out)
        throw Error(ErrorCode::Io, operation + " timed out");
    if (p.exit_code != 0)
        throw Error(ErrorCode::Incompatible, operation + " failed: " + p.output.substr(0, 2048));
}
} // namespace nexora::lifecycle
