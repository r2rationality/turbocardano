/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <algorithm>
#include <turbo/common/cli.hpp>
#include <turbo/common/test.hpp>
#include <turbo/json.hpp>
#include <turbo/plutus/costs-config.hpp>

using namespace turbo;

suite plutus_dataset_suite = [] {
    "cli::test-plutus-dataset"_test = [] {
        const auto &commands = cli::command::registry();
        const auto cmd = std::ranges::find_if(commands, [](const auto &candidate) {
            cli::config cfg {};
            candidate->configure(cfg);
            return cfg.name == "test-plutus-dataset";
        });
        if (cmd == commands.end())
            throw error { "test-plutus-dataset command missing" };

        const auto tmp = test_directory("plutus-dataset");
        const auto root = std::filesystem::path { tmp.path() };
        const auto models = root / "cost-models/protocol-version-11";
        const auto input = root / "protocol-version-11/v3/choose";
        const auto bare = input.parent_path() / "bare";
        std::filesystem::create_directories(models);
        std::filesystem::create_directories(input);
        std::filesystem::create_directories(bare);
        json::save_pretty((models / "v3.json").string(), json::value_from(
            std::vector<int64_t>(plutus::costs::cost_arg_names_v3().size(), 1)));
        file::write(input / "choose.uplc", std::string_view {
            "(program 1.0.0 [(force (builtin chooseUnit)) (con unit ()) (con unit ())])" });
        file::write(bare / "bare.flat", std::string_view { "0100004981" });
        const auto definitions = (root / "expectations.json").string();
        const auto report = (root / "results.json").string();
        json::object expected {
            { "id", "choose_v3" }, { "title", "choose" }, { "group", "" },
            { "protocol_version", "11.0" }, { "plutus_version", "V3" },
            { "evaluation", "(program 1.0.0 (con unit ()))" }, { "budget", nullptr }
        };
        auto unit = expected;
        unit["id"] = "bare_v3";
        unit["title"] = "bare";
        unit["budget"] = json::object { { "cpu", 2 }, { "mem", 2 } };
        const auto run = [&] {
            json::save_pretty(definitions, json::object {
                { "version", "1" }, { "scenario", "uplc-conformance" }, { "scenarios", json::array { expected, unit } }
            });
            (*cmd)->run({ tmp.path(), definitions }, { { "results-file", report } });
        };
        const auto check_failure = [&](const std::string_view message) {
            expect(throws<error>(run));
            const auto results = json::load(report);
            const std::string_view diagnostic { results.at("scenarios").as_array().at(0).at("error").as_string() };
            expect(diagnostic.contains(message)) << diagnostic;
        };
        run();
        expect(json::load(report).at("scenarios").as_array() == json::array { expected, unit });

        unit["id"] = expected.at("id");
        expect(throws<error>(run));
        unit["id"] = "bare_v3";
        expected["evaluation"] = "evaluation failure";
        check_failure("Evaluation outcome differs from expectations.json");
        expected["evaluation"] = "(program 1.0.0 (con unit ()))";
        expected["budget"] = json::object { { "cpu", 8 }, { "mem", 8 } };
        run();
        for (const auto key: { "cpu", "mem" }) {
            expected.at("budget").as_object().at(key) = 7;
            check_failure("Expected budget");
            expected.at("budget").as_object().at(key) = 8;
        }
        expected["budget"] = nullptr;
        file::write(input / "choose.flat.expected", std::string_view { "evaluation failure" });
        check_failure("Evaluation outcome differs from expected Flat");
        file::write(input / "choose.flat.expected", std::string_view { "ff" });
        check_failure("Expected Flat decode failed");
        file::write(input / "choose.flat.expected", std::string_view { "0100004981" });
        run();

        // A bare unit has the same result but a different input and cost, even with no published budget.
        file::write(input / "choose.flat", std::string_view { "0100004981" });
        expect(throws<error>(run));
        const auto results = json::load(report);
        const auto &scenarios = results.at("scenarios").as_array();
        expect_equal(size_t { 2 }, scenarios.size());
        expect(scenarios.at(1).as_object() == unit);
        const std::string_view diagnostic { scenarios.at(0).at("error").as_string() };
        expect(diagnostic.contains("Generic Flat input differs"));
        expect(diagnostic.contains("Optimized Flat used"));
    };
};
