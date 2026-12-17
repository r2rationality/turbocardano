/* This file is part of Daedalus Turbo project: https://github.com/sierkov/daedalus-turbo/
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2025 R2 Rationality OÜ (info at r2rationality dot com)
 * This code is distributed under the license specified in:
 * https://github.com/sierkov/daedalus-turbo/blob/main/LICENSE */

#include "test-process.hpp"
#include "test-runner.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <turbo/common/scheduler.hpp>
#include <turbo/common/test.hpp>
#include <turbo/zpp.hpp>

namespace {
    using test_clock = std::chrono::steady_clock;

    struct run_timing {
        test_clock::time_point start;
        std::chrono::duration<double> elapsed {};
        size_t tests = 0;
        size_t assertions = 0;
        size_t failed_tests = 0;
        size_t failed_assertions = 0;
        size_t suites = 0;
    };

    struct active_test {
        std::string name;
        size_t assertions;
        size_t failures;
        test_clock::time_point start;
        bool group = false;
        size_t child_failures = 0;
    };

    struct test_result {
        std::string name;
        double ms;
        size_t assertions;
        size_t direct_failures;
        bool failed;
        bool group;
    };

    run_timing total;
    std::vector<active_test> active;
    std::vector<test_result> results;

    void finish_suite(size_t tests, size_t assertions, size_t failed_tests, size_t failed_assertions)
    {
        total.elapsed = test_clock::now() - total.start;
        if (tests != total.tests || assertions != total.assertions)
            ++total.suites;
        total.tests = tests;
        total.assertions = assertions;
        total.failed_tests = failed_tests;
        total.failed_assertions = failed_assertions;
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
        const auto failures = failed - test.failures;
        results.push_back({ std::move(test.name), elapsed.count(), assertions, failures - test.child_failures,
            failures != 0, test.group });
        active.pop_back();
        if (!active.empty())
            active.back().child_failures += failures;
    }

    namespace fs = std::filesystem;
    using suite_list = decltype(turbo::test_config::runner().take_suites());

    struct suite_report {
        std::string file;
        size_t tests;
        size_t assertions;
        size_t failed_tests;
        size_t failed_assertions;
        double seconds;
        std::vector<test_result> timings;
    };

    auto ordered_suites()
    {
        auto suites = turbo::test_config::runner().take_suites();
        const auto rank = [](const auto &suite) {
            constexpr std::string_view heavy[] {
                "chunk-registry.test.cpp", "validator.test.cpp", "server.test.cpp",
                "p2p.test.cpp", "history.test.cpp", "state.test.cpp"
            };
            const auto file = suite.file.substr(suite.file.find_last_of("/\\") + 1);
            const auto priority = std::ranges::find(heavy, file) - std::begin(heavy);
            return std::pair { priority, suite.file };
        };
        std::ranges::stable_sort(suites, {}, rank);
        return suites;
    }

    bool capture_output(const fs::path &file)
    {
        const auto path = file.string();
        if (!std::freopen(path.c_str(), "w", stderr)) {
            fmt::print(stdout, "Cannot redirect test output to {}\n", path);
            return false;
        }
        std::setvbuf(stderr, nullptr, _IONBF, 0);
        return true;
    }

    void replay_output(const fs::path &file)
    {
        if (std::ifstream output { file }; output.peek() != std::char_traits<char>::eof())
            std::cerr << output.rdbuf();
    }

    int run_worker(const char *binary, const fs::path &worker, const suite_list &suites)
    {
        if (!fs::create_directory(worker))
            throw std::runtime_error("test worker directory already exists");
        if (!capture_output(worker / "output"))
            return 1;
        turbo::set_test_env("TMPDIR", worker.string());
        turbo::set_test_env("TMP", worker.string());
        turbo::set_test_env("TEMP", worker.string());
        // Keep nested pools bounded at the minimum supported by scheduler::wait_all.
        turbo::set_test_env("TURBO_WORKERS", "4");
        turbo::logger::init_log_path((worker / "turbo.log").string());
        turbo::init_tests(binary);
        auto &runner = turbo::test_config::runner();
        bool failed = false;
        for (size_t i = 0; i < suites.size(); ++i) {
            // Creating the directory claims the entire suite until the parent collects it.
            const auto dir = worker.parent_path() / std::to_string(i);
            if (!fs::create_directory(dir))
                continue;
            // The output filename identifies the worker even if it dies before saving its report.
            if (!capture_output(dir / worker.filename()))
                return 1;
            const auto before = total;
            runner.on(suites[i]);
            if (runner.run())
                failed = true;
            turbo::zpp::save((dir / "report").string(), suite_report {
                std::string { suites[i].file }, total.tests - before.tests, total.assertions - before.assertions,
                total.failed_tests - before.failed_tests, total.failed_assertions - before.failed_assertions,
                total.elapsed.count(), std::move(results)
            });
            results.clear();
        }
        return failed ? 1 : 0;
    }

    void collect_suite(const fs::path &dir, std::string_view file, std::string &owner)
    {
        if (!fs::is_directory(dir))
            throw std::runtime_error("suite was never claimed");
        for (const auto &entry: fs::directory_iterator(dir)) {
            const auto name = entry.path().filename().string();
            if (name.starts_with('w')) {
                owner = name;
                replay_output(entry.path());
                break;
            }
        }
        if (!fs::is_regular_file(dir / "report"))
            throw std::runtime_error("missing suite report");
        auto report = turbo::zpp::load<suite_report>((dir / "report").string());
        if (report.file != file || !report.tests || report.timings.empty()
                || report.failed_tests > report.tests || report.failed_assertions > report.assertions)
            throw std::runtime_error("invalid suite report");
        results.insert(results.end(), std::make_move_iterator(report.timings.begin()), std::make_move_iterator(report.timings.end()));
        ++total.suites;
        total.tests += report.tests;
        total.assertions += report.assertions;
        total.failed_tests += report.failed_tests;
        total.failed_assertions += report.failed_assertions;
        total.elapsed += std::chrono::duration<double> { report.seconds };
    }

    std::string suite_path(std::string_view path)
    {
        constexpr std::string_view prefix = "turbo/";
        const auto file = fs::path { path }.generic_string();
        const auto pos = file.rfind(prefix);
        return pos == file.npos ? file : file.substr(pos + prefix.size());
    }

    std::string suite_progress(const fs::path &root, const suite_list &suites)
    {
        size_t completed = 0;
        size_t pending = 0;
        std::string names;
        for (size_t i = 0; i < suites.size(); ++i) {
            const auto dir = root / std::to_string(i);
            std::error_code ec;
            if (fs::is_regular_file(dir / "report", ec)) {
                ++completed;
            } else if (fs::is_directory(dir, ec)) {
                ++pending;
                if (pending <= 3) {
                    names += pending == 1 ? ", pending " : ", ";
                    names += suite_path(suites[i].file);
                }
            } else {
                break;
            }
        }
        if (pending > 3)
            names += fmt::format(" and {} more", pending - 3);
        return fmt::format("{}/{} suites complete{}", completed, suites.size(), names);
    }

    auto run_parallel(const char *binary, const suite_list &suites)
    {
        if (suites.empty())
            throw std::runtime_error("no registered test suites");
        turbo::init_tests(binary);
        const auto count = std::min(suites.size(), turbo::scheduler::default_worker_count());
        const auto session = turbo::test_directory("tada");
        const auto root = fs::absolute(session.path());
        fmt::print(stderr, "Running {} suites in {} worker processes\n", suites.size(), count);
        std::fflush(stderr);
        std::vector<std::string> worker_errors(count, "did not return a status");
        const auto *profile = std::getenv("LLVM_PROFILE_FILE");
        if (!profile || !std::string_view { profile }.contains("%p"))
            turbo::set_test_env("LLVM_PROFILE_FILE", profile ? std::string { profile } + "-%p.profraw" : "default-%p.profraw");
        total.start = test_clock::now();
        auto workers = std::async(std::launch::async, [&] {
            turbo::scheduler sched { count };
            for (size_t i = 0; i < count; ++i) {
                sched.submit("test-worker", 0, [&, i] {
                    try {
                        worker_errors[i] = turbo::run_test_worker(binary, (root / fmt::format("w{}", i)).string());
                    } catch (const std::exception &ex) {
                        worker_errors[i] = ex.what();
                    }
                });
            }
            const bool ok = sched.process_ok(false);
            return std::pair { ok, test_clock::now() };
        });
        std::string previous;
        auto next_heartbeat = total.start;
        for (;;) {
            const auto state = workers.wait_for(std::chrono::seconds { 2 });
            const auto now = test_clock::now();
            auto progress = suite_progress(root, suites);
            if (progress != previous || now >= next_heartbeat) {
                const std::chrono::duration<double> elapsed = now - total.start;
                fmt::print(stderr, "[tests {:.1f} s] {}\n", elapsed.count(), progress);
                std::fflush(stderr);
                previous = std::move(progress);
                next_heartbeat = now + std::chrono::seconds { 30 };
            }
            if (state == std::future_status::ready)
                break;
        }
        const auto [ok, finished] = workers.get();
        std::string errors;
        if (!ok)
            errors += "  Test worker scheduler failed\n";
        const std::chrono::duration<double> wall = finished - total.start;
        std::ofstream log { turbo::logger::init_log_path(), std::ios::app };
        for (size_t i = 0; i < count; ++i) {
            const auto worker = root / fmt::format("w{}", i);
            if (std::ifstream part { worker / "turbo.log" }; part.peek() != std::char_traits<char>::eof())
                log << part.rdbuf();
            if (!worker_errors[i].empty()) {
                errors += fmt::format("  Worker w{} {}\n", i, worker_errors[i]);
                replay_output(worker / "output");
            }
        }
        for (size_t i = 0; i < suites.size(); ++i) {
            std::string owner;
            try {
                collect_suite(root / std::to_string(i), suites[i].file, owner);
            } catch (const std::exception &ex) {
                errors += fmt::format("  NO REPORT  {}{} ({})\n", suite_path(suites[i].file),
                    owner.empty() ? "" : " [" + owner + "]", ex.what());
            }
        }
        if (total.suites != suites.size())
            errors += fmt::format("  Suites      {}/{} reported, {} missing or invalid\n"
                "  Counts below cover reported suites only.\n", total.suites, suites.size(), suites.size() - total.suites);
        return std::pair { std::move(errors), wall };
    }

    int report_results(std::chrono::duration<double> wall, std::string_view errors, int status=0)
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
        fmt::print(stderr, "\nUnit test time\n"
            "  Wall-clock time         {:.3f} s\n"
            "  Cumulative suite time   {:.3f} s\n"
            "  Average concurrency     {:.2f} suites\n"
            "  Average per assertion   {} (n={})\n"
            "  Average per test suite  {} (n={})\n",
            wall.count(), seconds, wall.count() > 0 ? seconds / wall.count() : 0.0,
            average(seconds * 1'000'000, total.assertions, "us"), total.assertions,
            average(seconds * 1'000, total.suites, "ms"), total.suites);

        const bool failed = status != 0 || !errors.empty() || total.failed_tests || total.failed_assertions;
        std::string summary = failed ? "Test run failed\n" : "All tests passed\n";
        if (total.failed_assertions) {
            for (const auto &result: results) {
                if (result.direct_failures)
                    summary += fmt::format("  FAIL  {}  ({} failed assertion{})\n", result.name,
                        result.direct_failures, result.direct_failures == 1 ? "" : "s");
            }
        }
        summary += errors;
        summary += fmt::format("  Tests       {} total, {} failed\n  Assertions  {} total, {} failed",
            total.tests, total.failed_tests, total.assertions, total.failed_assertions);
        fmt::print(stderr, "\n{}\n", summary);
        turbo::logger::info("{}", summary);
        return failed ? 1 : 0;
    }
}

int main(const int argc, const char **argv)
{
    using reporter = boost::ut::reporter<turbo::test_printer>;
    reporter::run_started = [] { total.start = test_clock::now(); };
    reporter::suite_finished = finish_suite;
    reporter::test_started = start_test;
    reporter::test_finished = finish_test;
    const std::string_view filter = argc >= 2 ? argv[1] : "*";
    if (filter != "*" && filter != "--test-worker") {
        turbo::test_config::runner().suppress_summary();
        const auto status = turbo::run_tests(argc, argv);
        return report_results(total.elapsed, {}, status);
    }
    try {
        const auto suites = ordered_suites();
        if (filter == "--test-worker") {
            if (argc != 3)
                throw std::runtime_error("missing test worker directory");
            return run_worker(argv[0], argv[2], suites);
        }
        const auto [errors, wall] = run_parallel(argv[0], suites);
        return report_results(wall, errors);
    } catch (const std::exception &ex) {
        fmt::print(stderr, "Test runner failed: {}\n", ex.what());
        return 1;
    }
}
