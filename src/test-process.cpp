/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include "test-process.hpp"
#include <cerrno>
#include <cstdlib>
#include <system_error>
#ifdef _WIN32
#   include <process.h>
#else
#   include <spawn.h>
#   include <sys/wait.h>
#   include <unistd.h>
extern char **environ;
#endif

namespace turbo {
    int run_test_worker(std::string binary, std::string directory)
    {
#ifdef _WIN32
        const auto exe = '"' + binary + '"';
        const auto dir = '"' + directory + '"';
        const char *args[] { exe.c_str(), "--test-worker", dir.c_str(), nullptr };
        const auto status = _spawnvp(_P_WAIT, binary.c_str(), args);
        if (status == -1)
            throw std::system_error(errno, std::generic_category(), "spawn test worker");
        return static_cast<int>(status);
#else
        char option[] = "--test-worker";
        char *args[] { binary.data(), option, directory.data(), nullptr };
        pid_t pid;
        if (const auto err = posix_spawnp(&pid, binary.c_str(), nullptr, nullptr, args, environ))
            throw std::system_error(err, std::generic_category(), "spawn test worker");
        int status;
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR)
                throw std::system_error(errno, std::generic_category(), "wait for test worker");
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
    }

    void set_test_env(const char *name, const std::string &value)
    {
#ifdef _WIN32
        const auto err = _putenv_s(name, value.c_str());
#else
        const auto err = setenv(name, value.c_str(), 1) == 0 ? 0 : errno;
#endif
        if (err)
            throw std::system_error(err, std::generic_category(), name);
    }
}
