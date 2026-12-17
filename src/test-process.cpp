/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include "test-process.hpp"
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <system_error>
#include <turbo/common/format.hpp>
#ifdef _WIN32
#   include <process.h>
#else
#   include <spawn.h>
#   include <sys/wait.h>
#   include <unistd.h>
extern char **environ;
#endif

namespace turbo {
    std::string run_test_worker(std::string binary, std::string directory)
    {
#ifdef _WIN32
        const auto exe = '"' + binary + '"';
        const auto dir = '"' + directory + '"';
        const char *args[] { exe.c_str(), "--test-worker", dir.c_str(), nullptr };
        const auto status = _spawnvp(_P_WAIT, binary.c_str(), args);
        if (status == -1)
            throw std::system_error(errno, std::generic_category(), "spawn test worker");
        const auto code = static_cast<uint32_t>(status);
        if (code == 0xC0000005)
            return "crashed with an access violation (0xC0000005)";
        if (code >= 0xC0000000)
            return fmt::format("crashed with exception 0x{:08X}", code);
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
        if (WIFSIGNALED(status))
            return fmt::format("terminated by signal {}", WTERMSIG(status));
        const auto code = WEXITSTATUS(status);
#endif
        if (code != 0)
            return fmt::format("exited with status {}", code);
        return {};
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
