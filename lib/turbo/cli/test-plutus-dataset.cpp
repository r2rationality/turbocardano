/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <charconv>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <variant>
#include <fmt/chrono.h>
#include <turbo/common/cli.hpp>
#include <turbo/common/file.hpp>
#include <turbo/common/text.hpp>
#include <turbo/json.hpp>
#include <turbo/plutus/costs-config.hpp>
#include <turbo/plutus/flat.hpp>
#include <turbo/plutus/machine.hpp>
#include <turbo/plutus/uplc.hpp>

namespace turbo::cli::test_plutus_dataset {
    namespace fs = std::filesystem;
    using namespace plutus;
    using scenario_key = std::tuple<std::string, std::string, std::string>;

    struct vector_info {
        fs::path path;
        uint64_t protocol;
        unsigned language;
    };

    static std::string scenario_id(const std::string &path)
    {
        std::string id {};
        for (auto c: path) {
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                id += c;
            else if (!id.empty() && id.back() != '_')
                id += '_';
        }
        return id;
    }

    static uint64_t protocol_version(const std::string_view folder)
    {
        constexpr std::string_view prefix = "protocol-version-";
        if (!folder.starts_with(prefix))
            throw error { "unsupported protocol directory: {}", folder };
        return from_text<uint64_t>(folder.substr(prefix.size()));
    }

    static std::map<scenario_key, vector_info> index_vectors(const fs::path &root)
    {
        std::map<scenario_key, vector_info> vectors {};
        for (const auto &path: file::files_with_ext_path(root.string(), ".uplc")) {
            const auto relative = path.lexically_relative(root);
            auto part = relative.begin();
            const auto protocol = protocol_version((part++)->string());
            if (part == relative.end())
                throw error { "missing language directory: {}", relative };
            const auto language = (part++)->string();
            fs::path case_path {};
            for (; part != relative.end(); ++part)
                case_path /= *part;
            const auto id = scenario_id(case_path.parent_path().generic_string());
            bool supported = false;
            for (unsigned v = 1; v <= 3; ++v) {
                if (language != "all" && language != fmt::format("v{}", v))
                    continue;
                supported = true;
                scenario_key key { fmt::format("{}_v{}", id, v), fmt::format("{}.0", protocol), fmt::format("V{}", v) };
                if (!vectors.emplace(std::move(key), vector_info { path, protocol, v }).second)
                    throw error { "duplicate dataset vector: {}", relative };
            }
            if (!supported)
                throw error { "unsupported language directory: {}", relative };
        }
        return vectors;
    }

    static costs::runtime_model load_cost_model(const fs::path &root, const vector_info &info)
    {
        const auto path = root / "cost-models" / fmt::format("protocol-version-{}", info.protocol)
            / fmt::format("v{}.json", info.language);
        auto values = json::value_to<cardano::plutus_cost_model::raw_value_type>(json::load(path.string()));
        const auto &names = info.language == 1 ? costs::cost_arg_names_v1()
            : info.language == 2 ? costs::cost_arg_names_v2() : costs::cost_arg_names_v3();
        if (values.size() != names.size())
            throw error { "unsupported cost model size in {}: {}", path, values.size() };
        cardano::plutus_cost_models models {};
        models.items.emplace(info.language - 1, cardano::plutus_cost_model { std::move(values), names });
        const auto typ = cardano::script_type_from_str(fmt::format("v{}", info.language));
        return costs::ingest(models).for_script(typ, builtins::semantics_variant(typ, info.protocol));
    }

    static bool is_failure(const std::string_view text)
    {
        return text == "parse/decode error" || text == "evaluation failure" || text == "out of budget";
    }

    struct program {
        version ver;
        term expr;

        bool operator==(const program &) const =default;
    };
    using outcome = std::variant<program, std::string>;

    static program decode_flat(allocator &alloc, std::string hex, const cardano::script_type typ, const uint64_t protocol)
    {
        std::erase_if(hex, [](const char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; });
        const flat::script script { alloc, uint8_vector::from_hex(hex), typ, protocol, false };
        return { script.version(), script.program() };
    }

    static std::pair<json::object, bool> observe(const json::object &expected, const vector_info &info, const costs::runtime_model &model)
    {
        json::object result {};
        for (const auto *key: { "id", "title", "group", "plutus_version", "protocol_version" })
            result[key] = expected.at(key);
        result["budget"] = nullptr;
        const std::string_view expected_text { expected.at("evaluation").as_string() };
        const auto diagnose = [&](const std::string &message, const bool warn=true) {
            if (warn)
                logger::warn("{}: {}", info.path, message);
            auto [it, inserted] = result.emplace("error", message);
            if (!inserted) {
                it->value().as_string().append("\n");
                it->value().as_string().append(message);
            }
        };
        const auto read_optional = [&](const char *extension) -> std::optional<std::string> {
            auto path = info.path;
            path.replace_extension(extension);
            if (fs::is_regular_file(path))
                return std::string { file::read(path.string()).str() };
            return {};
        };
        auto source = file::read(info.path.string());
        const auto flat_source = read_optional(".flat");
        const auto flat_expected = read_optional(".flat.expected");
        const auto typ = cardano::script_type_from_str(fmt::format("v{}", info.language));
        allocator alloc {};
        outcome actual { "parse/decode error" };
        try {
            const uplc::script script { alloc, std::move(source), typ, info.protocol };
            if (flat_source) {
                try {
                    if (program { script.version(), script.program() } != decode_flat(alloc, *flat_source, typ, info.protocol))
                        diagnose("UPLC and Flat input programs differ");
                } catch (const std::exception &ex) {
                    diagnose(fmt::format("Flat input decode failed: {}", ex.what()));
                }
            }
            actual = "evaluation failure";
            machine evaluator { alloc, model, typ, cardano::ex_units { 14'000'000, 10'000'000'000 },
                info.protocol, script.version() };
            const auto [expr, cost] = evaluator.evaluate(script.program());
            actual = program { script.version(), expr };
            if (!expected.at("budget").is_null())
                result["budget"] = json::object { { "cpu", cost.steps }, { "mem", cost.mem } };
        } catch (const budget_exceeded &ex) {
            actual = "out of budget";
            diagnose(ex.what(), expected_text != "out of budget");
        } catch (const std::exception &ex) {
            const auto *failure = std::get_if<std::string>(&actual);
            diagnose(ex.what(), !failure || *failure != expected_text);
        }

        const auto parse_reference = [&](std::string_view text, const bool flat_format) -> std::optional<outcome> {
            const auto first = text.find_first_not_of(" \t\r\n");
            text = first == text.npos ? std::string_view {} : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
            if (is_failure(text))
                return outcome { std::string { text } };
            try {
                if (flat_format)
                    return outcome { decode_flat(alloc, std::string { text }, typ, info.protocol) };
                const uplc::script script { alloc, uint8_vector { text } };
                return outcome { program { script.version(), script.program() } };
            } catch (const std::exception &ex) {
                diagnose(fmt::format("Expected {} decode failed: {}", flat_format ? "Flat" : "UPLC", ex.what()));
                return {};
            }
        };
        const auto reference = parse_reference(expected_text, false);
        const bool matches = reference && actual == *reference;
        if (reference && !matches)
            diagnose("Evaluation outcome differs from expected UPLC");
        if (flat_expected) {
            if (const auto flat_reference = parse_reference(*flat_expected, true)) {
                if (reference && *reference != *flat_reference)
                    diagnose("Expected UPLC and Flat outcomes differ");
                if (actual != *flat_reference)
                    diagnose("Evaluation outcome differs from expected Flat");
            }
        }
        if (const auto *value = std::get_if<program>(&actual)) {
            // Reuse reference spelling only after the same structural comparison as machine.test.cpp.
            result["evaluation"] = matches ? std::string { expected_text }
                : fmt::format("(program {} {})", value->ver, value->expr);
        } else {
            result["evaluation"] = std::get<std::string>(actual);
        }
        const auto &expected_budget = expected.at("budget");
        const auto &actual_budget = result.at("budget");
        const bool budget_matches = expected_budget.is_null() || (!actual_budget.is_null()
            && expected_budget.at("cpu").to_number<int64_t>() == actual_budget.at("cpu").to_number<int64_t>()
            && expected_budget.at("mem").to_number<int64_t>() == actual_budget.at("mem").to_number<int64_t>());
        return { std::move(result), matches && budget_matches };
    }

    struct cmd: command {
        void configure(config &cmd) const override
        {
            cmd.name = "test-plutus-dataset";
            cmd.desc = "record observations for the node-diversity UPLC conformance scenario";
            cmd.args.expect({ "<dataset-dir>", "<expectations-json>" });
            cmd.opts.try_emplace("results-file", "output JSON report", "plutus-results.json");
        }

        void run(const arguments &args, const options &opts) const override
        {
            const fs::path root { args.at(0) };
            const auto definitions = json::load(args.at(1));
            if (definitions.at("version").as_string() != "1" || definitions.at("scenario").as_string() != "uplc-conformance")
                throw error { "unsupported UPLC expectations: {}", args.at(1) };
            const auto &expected = definitions.at("scenarios").as_array();
            if (expected.empty())
                throw error { "UPLC expectations contain no scenarios" };
            auto vectors = index_vectors(root);
            std::map<std::pair<uint64_t, unsigned>, costs::runtime_model> models {};
            json::array observations {};
            observations.reserve(expected.size());
            size_t successful_cases = 0;
            for (const auto &item: expected) {
                const auto &entry = item.as_object();
                scenario_key key { std::string { entry.at("id").as_string() },
                    std::string { entry.at("protocol_version").as_string() },
                    std::string { entry.at("plutus_version").as_string() } };
                const auto vector = vectors.extract(key);
                if (vector.empty())
                    throw error { "missing or repeated vector for {} protocol {} language {}", std::get<0>(key), std::get<1>(key), std::get<2>(key) };
                const auto &info = vector.mapped();
                const auto model_key = std::pair { info.protocol, info.language };
                auto model = models.find(model_key);
                if (model == models.end())
                    model = models.emplace(model_key, load_cost_model(root, info)).first;
                auto [observation, successful] = observe(entry, info, model->second);
                successful_cases += successful;
                observations.emplace_back(std::move(observation));
            }
            const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            const json::object report {
                { "version", "1" }, { "scenario", "uplc-conformance" },
                { "generated_at", fmt::format("{:%Y-%m-%dT%H:%M:%SZ}", fmt::gmtime(now)) },
                { "implementation", json::object { { "name", "TurboCardano" } } },
                { "scenarios", std::move(observations) }
            };
            const fs::path output { opts.at("results-file").value() };
            if (output.has_parent_path())
                fs::create_directories(output.parent_path());
            json::save_pretty(output.string(), report);
            logger::info("Plutus conformance: {}/{} successful ({:.3f}%); report: {}",
                successful_cases, expected.size(), 100.0 * successful_cases / expected.size(), output);
        }
    };

    static auto instance = command::reg(std::make_shared<cmd>());
}
