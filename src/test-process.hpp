#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <string>

namespace turbo {
    int run_test_worker(std::string binary, std::string directory);
    void set_test_env(const char *name, const std::string &value);
}
