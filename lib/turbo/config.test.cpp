/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <cstdlib>
#include <concepts>
#include <turbo/common/scope-exit.hpp>
#include <turbo/common/test.hpp>
#include <turbo/config.hpp>

using namespace turbo;

namespace {
    static void my_setenv(const char *name, const char *val)
    {
        if (name == nullptr) [[unlikely]]
            throw error("my_setenv: name cannot be null!");
#if _WIN32
        std::string putexpr { fmt::format("{}={}", name, val != nullptr ? val : "") };
        putenv(putexpr.c_str());
#else
        if (val != nullptr)
            setenv(name, val, 1);
        else
            unsetenv(name);
#endif
    }
}

suite config_suite = [] {
    static_assert(std::movable<config_json>);
    static_assert(std::movable<config_file>);
    static_assert(std::movable<configs_mock>);
    static_assert(std::movable<configs_dir>);
    "config"_test = [] {
        "named networks"_test = [] {
            for (const auto name: {"mainnet", "preview", "preprod", "sanchonet"})
                expect_equal(configs_dir::network_path(name), install_path(fmt::format("etc/{}", name)));
            for (const auto name: {"", ".", "..", "../mainnet"})
                expect(throws<error>([&] { configs_dir::network_path(name); }));
        };
        "network requires only config.json"_test = [] {
            const auto dir = test_directory(install_path("etc/test-network-path"));
            const auto name = std::filesystem::path { dir.path() }.filename().string();
            expect(throws<error>([&] { configs_dir::network_path(name); }));
            const auto path = dir.path() + "/config.json";
            json::save_pretty(path, json::object{});
            expect_equal(configs_dir::network_path(name), dir.path());
            std::filesystem::remove(path);
            std::filesystem::create_directory(path);
            expect(throws<error>([&] { configs_dir::network_path(name); }));
        };
        "path_absolute"_test = [] {
#ifdef _WIN32
            expect_equal(true, std::filesystem::path { "D:/home/dev/some-dir/logs" }.is_absolute());
            expect_equal(false, std::filesystem::path { "D:/home/dev/some-dir/logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "D:home/dev/some-dir/logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "/dev/some-dir/logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "dev/some-dir/logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "D:\\home\\dev\\some-dir\\logs" }.is_absolute());
            expect_equal(false, std::filesystem::path { "D:\\home\\dev\\some-dir\\logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "D:home\\dev\\some-dir\\logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "\\dev\\some-dir\\logs" }.is_relative());
            expect_equal(true, std::filesystem::path { "dev\\some-dir\\logs" }.is_relative());
#else
            expect_equal(true, std::filesystem::path { "/home/dev/some-dir/logs" }.is_absolute());
            expect_equal(false, std::filesystem::path { "/home/dev/some-dir/logs" }.is_relative());
#endif
        };
        "required"_test = [] {
            const auto &cfg = configs_dir::get();
            expect(cfg.at("turbo").at("vkey").as_string() == std::string_view { "F961D8754397FA2C39D69C97D598566A5E03C34E40FF71DB792E103380E7C105" });
            expect(cfg.at("topology").at("bootstrapPeers").at(0).at("address").as_string() == std::string_view { "backbone.cardano.iog.io" });
        };
        "non-standard-location"_test = [] {
            expect(std::getenv("TURBO_ETC") == nullptr);
            expect_equal(install_path("etc/mainnet"), configs_dir::default_path());
            {
                const scope_exit restore { [] { my_setenv("TURBO_ETC", nullptr); } };
                my_setenv("TURBO_ETC", "./etc-missing");
                expect(std::getenv("TURBO_ETC") != nullptr);
                expect_equal(std::string { "./etc-missing" }, configs_dir::default_path());
                expect(throws([] { configs_dir cfg { configs_dir::default_path() }; }));
            }
            expect(std::getenv("TURBO_ETC") == nullptr);
        };
        "non-standard-location override"_test = [] {
            expect(std::getenv("TURBO_ETC") == nullptr);
            expect_equal(install_path("etc/mainnet"), configs_dir::default_path());
            {
                const scope_exit restore { [] { configs_dir::set_default_path({}); } };
                configs_dir::set_default_path("./new-path");
                expect(configs_dir::default_path() == "./new-path") << configs_dir::default_path();
                expect(throws([] { configs_dir cfg { configs_dir::default_path() }; }));
            }
            expect_equal(install_path("etc/mainnet"), configs_dir::default_path());
        };
        "mock"_test = [] {
            configs_mock::map_type cfg_data {};
            cfg_data.emplace("turbo", json::object {
                { "vkey", std::string_view { "F961D8754397FA2C39D69C97D598566A5E03C34E40FF71DB792E103380E7C105" } },
            });
            cfg_data.emplace("cardano", json::object {
                { "networkMagic", 764824073 },
            });
            configs_mock cfg { std::move(cfg_data) };
            expect(cfg.at("turbo").at("vkey").as_string() == std::string_view { "F961D8754397FA2C39D69C97D598566A5E03C34E40FF71DB792E103380E7C105" });
            expect(cfg.at("cardano").at("networkMagic").as_int64() == 764824073LL);
        };
        "consider_bin_dir"_test = [] {
            const std::string test_file { "tmp/file.txt" };
            const auto orig_path = install_path(test_file);
            // Ignores an attempt to set install_dir to an improper location
            consider_bin_dir("/unknown/dir");
            expect_equal(orig_path, install_path(test_file));
        };
    };
};
