/* This file is part of Daedalus Turbo project: https://github.com/sierkov/daedalus-turbo/
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2025 R2 Rationality OÜ (info at r2rationality dot com)
 * This code is distributed under the license specified in:
 * https://github.com/sierkov/daedalus-turbo/blob/main/LICENSE */

#include "test-runner.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <turbo/common/test.hpp>

namespace {
    using test_clock = std::chrono::steady_clock;

    struct run_timing {
        test_clock::time_point start;
        std::chrono::duration<double> elapsed {};
        size_t tests = 0;
        size_t assertions = 0;
        size_t suites = 0;
    };

    struct active_test {
        std::string name;
        size_t assertions;
        size_t failures;
        test_clock::time_point start;
        bool group = false;
    };

    struct test_result {
        std::string name;
        double ms;
        size_t assertions;
        bool failed;
        bool group;
    };

    run_timing total;
    std::vector<active_test> active;
    std::vector<test_result> results;

    void finish_suite(size_t tests, size_t assertions)
    {
        total.elapsed = test_clock::now() - total.start;
        if (tests != total.tests || assertions != total.assertions)
            ++total.suites;
        total.tests = tests;
        total.assertions = assertions;
    }

    void start_test(std::string_view name, size_t passed, size_t failed)
    {
        std::string path;
        if (!active.empty()) {
            active.back().group = true;
            path = active.back().name + ".";
        }
        path += name;
        active.push_back({ std::move(path), passed + failed, failed, test_clock::now() });
    }

    void finish_test(size_t passed, size_t failed)
    {
        auto &test = active.back();
        const std::chrono::duration<double, std::milli> elapsed = test_clock::now() - test.start;
        const auto assertions = passed + failed - test.assertions;
        if (test.group)
            fmt::print(stderr, "\n {} total", test.name);
        fmt::print(stderr, " [{:.3f} ms, {} asserts] ", elapsed.count(), assertions);
        results.push_back({ std::move(test.name), elapsed.count(), assertions, failed != test.failures, test.group });
        active.pop_back();
    }

    void report_timings()
    {
        std::ranges::sort(results, std::greater {}, &test_result::ms);
        std::ofstream report;
        const auto *path = std::getenv("TURBO_TEST_TIMINGS_FILE");
        if (path) {
            report.open(path);
            report << "elapsed_ms\tassertions\tstatus\tkind\ttest\n";
        }
        size_t shown = 0;
        for (const auto &result: results) {
            const auto *status = result.failed ? "FAIL" : "PASS";
            if (path)
                report << fmt::format("{:.3f}\t{}\t{}\t{}\t{}\n", result.ms, result.assertions, status,
                    result.group ? "group" : "test", result.name);
            if (!result.group && shown < 20) {
                if (!shown)
                    fmt::print(stderr, "\nSlowest tests (excluding groups)\n");
                fmt::print(stderr, "{:10.3f} ms  {:6} asserts  {}  {}\n", result.ms, result.assertions, status, result.name);
                ++shown;
            }
        }
        if (path) {
            report.close();
            if (!report)
                fmt::print(stderr, "Failed to write test timings to {}\n", path);
        }
        const auto average = [](double elapsed, size_t count, std::string_view unit) {
            return count ? fmt::format("{:.3f} {}", elapsed / static_cast<double>(count), unit) : "n/a";
        };
        const auto seconds = total.elapsed.count();
        fmt::print(stderr, "\nUnit test time  {:.3f} s total\n"
            "  Average per assertion   {} (n={})\n"
            "  Average per test suite  {} (n={})\n",
            seconds, average(seconds * 1'000'000, total.assertions, "us"), total.assertions,
            average(seconds * 1'000, total.suites, "ms"), total.suites);
    }
}

int main(const int argc, const char **argv)
{
    using reporter = boost::ut::reporter<turbo::test_printer>;
    reporter::run_started = [] { total.start = test_clock::now(); };
    reporter::suite_finished = finish_suite;
    reporter::test_started = start_test;
    reporter::test_finished = finish_test;
    const auto status = turbo::run_tests(argc, argv);
    report_timings();
    return status;
}
