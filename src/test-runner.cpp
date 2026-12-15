/* This file is part of Daedalus Turbo project: https://github.com/sierkov/daedalus-turbo/
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2025 R2 Rationality OÜ (info at r2rationality dot com)
 * This code is distributed under the license specified in:
 * https://github.com/sierkov/daedalus-turbo/blob/main/LICENSE */

#ifdef MI_OVERRIDE
#   include <mimalloc-new-delete.h>
#endif

#include "test-runner.hpp"
#include <iostream>
#include <memory>
#include <turbo/common/logger.hpp>
#include <turbo/common/test.hpp>
#include <turbo/config.hpp>

namespace turbo {
    void init_tests(const char *binary)
    {
#ifdef MI_OVERRIDE
        std::cerr << "DT_INIT: mimalloc " << mi_version() << '\n';
#endif
        consider_bin_dir(binary);
        for (const auto &sink: logger::get().sinks()) {
            if (const auto console = std::dynamic_pointer_cast<spdlog::sinks::stderr_color_sink_mt>(sink))
                console->set_level(logger::level::err);
        }
        logger::debug("run-test {}", binary);
    }

    int run_tests(const int argc, const char **argv)
    {
        init_tests(argv[0]);
        auto &runner = boost::ut::cfg<boost::ut::override>;
        if (argc >= 2) {
            std::cerr << "using test-filter mask: " << argv[1] << '\n';
            runner = { .filter = argv[1] };
        }
        const bool failed = runner.run();
        logger::info("run-test finished with {}", failed ? "failures" : "success");
        return failed ? 1 : 0;
    }
}
