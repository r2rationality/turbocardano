/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/base64.hpp>
#include <turbo/cardano/common/config.hpp>
#include <turbo/cardano/ledger/conway.hpp>
#include <turbo/common/test.hpp>
#include <concepts>
#include <initializer_list>
#include <type_traits>
#include <utility>

using namespace turbo;
using namespace turbo::cardano;

namespace {
    configs_mock::map_type dijkstra_config_files(const std::string_view network = "dijkstra")
    {
        const configs_dir source { configs_dir::network_path(network) };
        configs_mock::map_type files;
        for (const auto name: {"config", "byron-genesis", "shelley-genesis", "alonzo-genesis", "conway-genesis", "dijkstra-genesis"})
            files.emplace(name, config_json { source.at(name) });
        return files;
    }

    void replace_dijkstra_genesis(configs_mock::map_type &files, json::object genesis)
    {
        files.at("dijkstra-genesis") = config_json { std::move(genesis) };
        auto node = files.at("config").json();
        node.at("DijkstraGenesisHash") = fmt::format("{}",
            crypto::blake2b::digest<block_hash>(files.at("dijkstra-genesis").bytes()));
        files.at("config") = config_json { std::move(node) };
    }

    void replace_shelley_genesis(configs_mock::map_type &files, json::object genesis)
    {
        files.at("shelley-genesis") = config_json { std::move(genesis) };
        auto node = files.at("config").json();
        node.at("ShelleyGenesisHash") = fmt::format("{}",
            crypto::blake2b::digest<block_hash>(files.at("shelley-genesis").bytes()));
        files.at("config") = config_json { std::move(node) };
    }

    void edit_genesis(configs_mock::map_type &files, const std::string &name, const std::string &hash_key,
            std::initializer_list<std::pair<std::string_view, std::string_view>> replacements)
    {
        auto &file = files.at(name);
        std::string text { static_cast<std::string_view>(file.bytes()) };
        for (const auto &[from, to]: replacements) {
            const auto pos = text.find(from);
            if (pos == std::string::npos) [[unlikely]]
                throw error{"missing genesis fixture text: {}", from};
            text.replace(pos, from.size(), to);
        }
        file = config_json { std::string_view { text } };
        auto node = files.at("config").json();
        node.at(hash_key) = fmt::format("{}", crypto::blake2b::digest<block_hash>(file.bytes()));
        files.at("config") = config_json { std::move(node) };
    }

    cardano::config window_config(const rational_u64 &f, const uint64_t k, const uint64_t epoch_length = 1'000)
    {
        auto files = dijkstra_config_files();
        auto genesis = files.at("shelley-genesis").json();
        genesis.at("activeSlotsCoeff") = json::object { { "numerator", f.numerator }, { "denominator", f.denominator } };
        genesis.at("securityParam") = k;
        genesis.at("epochLength") = epoch_length;
        replace_shelley_genesis(files, std::move(genesis));
        return cardano::config { configs_mock { std::move(files) } };
    }
}

suite cardano_config_suite = [] {
    "cardano::config"_test = [] {
        static_assert(std::is_nothrow_move_constructible_v<cardano::config>);
        static_assert(std::is_nothrow_move_assignable_v<cardano::config>);
        static_assert(std::movable<cardano::config>);
        const cardano::config cfg {};
        "genesis decimal conversion is explicit and independent of field names"_test = [] {
            constexpr std::string_view text = R"({
                "activeSlotsCoeff":0.050,
                "slotLength":0.1,
                "array":[0.125,true,null,"0.5",-3,{"futureField":0.5000000000000000001},[1e-7],2.0,0.25],
                "notes":"\"activeSlotsCoeff\":0.125",
                "protocolParams":{"rho":1e-7,"tau":"0.57","a0":2},
                "staking":{"pools":{"id":{"margin":0.57}}},
                "committee":{"threshold":0.5}
            })";
            const config_json file { text };
            const auto doc = genesis_with_rationals(file);
            const auto &f = doc.at("activeSlotsCoeff");
            expect(f.is_object());
            expect(rational_u64::from_json(f) == rational_u64 { 1, 20 });
            expect(file.at("activeSlotsCoeff").is_double());
            expect(static_cast<std::string_view>(file.bytes()) == text);
            expect(doc.at("notes") == file.at("notes"));
            expect(rational_u64::from_json(doc.at("slotLength")) == rational_u64 { 1, 10 });
            const auto &array = doc.at("array").as_array();
            const auto &original = file.at("array").as_array();
            expect(original.at(0).is_double());
            expect(rational_u64::from_json(array.at(0)) == rational_u64 { 1, 8 });
            for (size_t i = 1; i <= 4; ++i)
                expect(array.at(i) == original.at(i));
            expect(rational_u64::from_json(array.at(5).at("futureField"))
                == rational_u64 { 5'000'000'000'000'000'001ULL, 10'000'000'000'000'000'000ULL });
            expect(rational_u64::from_json(array.at(6).as_array().at(0)) == rational_u64 { 1, 10'000'000 });
            expect(rational_u64::from_json(array.at(7)) == rational_u64 { 2, 1 });
            expect(rational_u64::from_json(array.at(8)) == rational_u64 { 1, 4 });
            const auto &params = doc.at("protocolParams");
            expect(rational_u64::from_json(params.at("rho")) == rational_u64 { 1, 10'000'000 });
            expect(throws<error>([&] { rational_u64::from_json(params.at("tau")); }));
            expect(params.at("a0") == file.at("protocolParams").at("a0"));
            const auto &pool = doc.at("staking").at("pools").at("id");
            expect(rational_u64::from_json(pool.at("margin")) == rational_u64 { 57, 100 });
            expect(rational_u64::from_json(doc.at("committee").at("threshold")) == rational_u64 { 1, 2 });
            expect(throws([&] {
                const config_json duplicate { R"({"protocolParams":{"rho":0.1,"r\u0068o":0.2}})" };
                genesis_with_rationals(duplicate);
            }));
        };
        "active slot coefficient retains the decimal in the hashed file"_test = [] {
            const auto with_coefficient = [](std::string_view token) {
                auto files = dijkstra_config_files();
                const auto field = fmt::format(R"("activeSlotsCoeff": {})", token);
                edit_genesis(files, "shelley-genesis", "ShelleyGenesisHash", {
                    { R"("activeSlotsCoeff": 0.050)", field },
                    { R"("epochLength": 86400)", R"("epochLength": 21600000000)" }
                });
                return cardano::config { configs_mock { std::move(files) } };
            };
            struct example {
                std::string_view token;
                rational_u64 expected;
            };
            for (const auto &[token, expected]: {
                    example { "0.050000001", { 50'000'001, 1'000'000'000 } },
                    example { "0.0000001", { 1, 10'000'000 } },
                    example { "1e-19", { 1, 10'000'000'000'000'000'000ULL } },
                    example { "1e-7", { 1, 10'000'000 } },
                    example { "0.57", { 57, 100 } },
                    example { "0.5700000000000000000000", { 57, 100 } },
                    example { "0.1234567891", { 1'234'567'891, 10'000'000'000ULL } },
                    example { "0.1234567890123456789", { 1'234'567'890'123'456'789ULL, 10'000'000'000'000'000'000ULL } },
                    example { "1.0", { 1, 1 } },
                    example { R"({"numerator":2,"denominator":4})", { 2, 4 } },
                    example { R"({"numerator":2.0,"denominator":4e0})", { 2, 4 } } }) {
                const auto network = with_coefficient(token);
                expect(network.shelley_active_slots_coeff == expected) << token;
            }
            const auto near_one = with_coefficient("0.9999999999999999999");
            expect(near_one.shelley_active_slots_coeff == rational_u64 { 9'999'999'999'999'999'999ULL, 10'000'000'000'000'000'000ULL });
            expect_equal(near_one.shelley_epoch_blocks, near_one.shelley_epoch_length - 1);
            for (const auto token: { "0", "-0.5", "1.0000000000000000001", "1e-20", R"("0.57")",
                    R"({"numerator":1,"denominator":0})", R"({"numerator":1,"denominator":10000000000000000001})",
                    R"({"numerator":1.0000000000000000001,"denominator":2})" })
                expect(throws([&] { with_coefficient(token); })) << token;
        };
        "genesis readers use original numeric tokens across eras"_test = [] {
            auto files = dijkstra_config_files();
            edit_genesis(files, "shelley-genesis", "ShelleyGenesisHash", {
                { R"("rho": 0.0030)", R"("r\u0068o": 1e-7)" },
                { R"("tau": 0.2)", R"("tau": 0.57)" },
                { R"("a0": 0.3)", R"("a0": 1844674407370955161.6)" },
                { R"("decentralisationParam": 1)", R"("decentralisationParam": 0.050000001)" },
                { R"("margin": 0)", R"("margin": 0.57)" }
            });
            edit_genesis(files, "alonzo-genesis", "AlonzoGenesisHash", {
                { R"("priceSteps": 0.0000721)", R"("priceSteps": 1e-19)" }
            });
            edit_genesis(files, "conway-genesis", "ConwayGenesisHash", {
                { R"("committeeNormal": 0.67)", R"("committeeNormal": 0.5000000000000000001)" },
                { R"("committeeNormal": 0.51)", R"("committeeNormal": 0.5)" },
                { R"("minFeeRefScriptCostPerByte": 15)", R"("minFeeRefScriptCostPerByte": 15.57)" }
            });
            edit_genesis(files, "dijkstra-genesis", "DijkstraGenesisHash", {
                { R"("minPoolMargin": 0.015)", R"("minPoolMargin": 0.5000000000000000001)" }
            });
            const cardano::config network { configs_mock { std::move(files) } };
            const auto &p = network.shelley_protocol_params;
            expect(p.expansion_rate == rational_u64 { 1, 10'000'000 });
            expect(p.treasury_growth_rate == rational_u64 { 57, 100 });
            expect(p.pool_pledge_influence == rational_u64 { 9'223'372'036'854'775'808ULL, 5 });
            expect(p.decentralization == rational_u64 { 50'000'001, 1'000'000'000 });
            const auto &pools = network.shelley_initial_state.pools;
            expect(!pools.empty() && pools.begin()->second.margin == rational_u64 { 57, 100 });
            constexpr uint64_t scale = 10'000'000'000'000'000'000ULL;
            constexpr rational_u64 above_half { scale / 2 + 1, scale };
            expect(network.alonzo_protocol_params.ex_unit_prices.steps == rational_u64 { 1, scale });
            expect(network.conway_drep_voting_thresholds.committee_normal == above_half);
            expect(network.conway_pool_voting_thresholds.committee_normal == rational_u64 { 1, 2 });
            expect(network.conway_protocol_params.min_fee_ref_script_cost_per_byte == rational_u64 { 1557, 100 });
            expect(network.conway_committee_threshold == rational_u64 { 2, 3 });
            expect(network.dijkstra_genesis.has_value());
            if (network.dijkstra_genesis) {
                expect(network.dijkstra_genesis->min_pool_margin == above_half);
                expect(network.dijkstra_genesis->parameters.at("minPoolMargin").is_double());
            }
        };
        "DRep voting thresholds reject values above one before rounding"_test = [] {
            auto files = dijkstra_config_files();
            edit_genesis(files, "conway-genesis", "ConwayGenesisHash", {
                { R"("committeeNormal": 0.67)", R"("committeeNormal": 1.0000000000000000001)" }
            });
            expect(throws<error>([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
        };
        "consensus windows use exact rational ceilings"_test = [&] {
            const auto check = [](const cardano::config &network, const uint64_t rewards_window,
                    const uint64_t stability, const uint64_t randomness) {
                expect_equal(network.shelley_rewards_ready_slot, network.shelley_epoch_length - rewards_window);
                expect_equal(network.shelley_stability_window, stability);
                expect_equal(network.shelley_randomness_stabilization_window, randomness);
                expect_equal(network.shelley_voting_deadline, randomness);
            };
            check(cfg, 86'400, 129'600, 172'800);
            check(window_config({ 7, 20 }, 7), 40, 60, 80);
            check(window_config({ 7, 20 }, 21), 120, 180, 240);
            check(window_config({ 7, 20 }, 1), 6, 9, 12);
            constexpr auto word_max = std::numeric_limits<uint64_t>::max();
            check(window_config({ word_max - 1, word_max }, 1), 3, 4, 5);
            check(window_config({ 4, word_max }, 1, word_max), 1ULL << 63, 3ULL << 62, word_max);
            // For M = 2^64 - 1, M^2 / (M - 1) = 2^64 + 1 / (M - 1).
            check(window_config({ word_max - 1, word_max }, word_max), 1, 1, 1);
        };
        "Babbage and Conway freeze the candidate nonce at their respective cutoffs"_test = [] {
            const auto network = window_config({ 7, 20 }, 21);
            const auto &initial = network.shelley_genesis_hash;
            const auto updated = vrf_nonce_accumulate(initial, vrf_nonce_value(vrf_result {}));
            const auto check = [&](ledger::shelley::vrf_state &state, const uint64_t era, const uint64_t cutoff) {
                expect_equal(state.max_epoch_slot(), cutoff);
                for (const auto slot: { cutoff - 1, cutoff, cutoff + 1 }) {
                    state.clear();
                    state.process_updates({ { .slot=slot, .era=era } });
                    state.finish_epoch({});
                    expect_equal(state.nonce_epoch(), slot < cutoff ? updated : initial);
                }
            };
            ledger::babbage::vrf_state babbage { ledger::shelley::vrf_state { network } };
            check(babbage, 6, 820);
            ledger::conway::vrf_state conway { std::move(babbage) };
            check(conway, 7, 760);
        };
        "embedded and legacy Shelley genesis injections agree"_test = [] {
            auto files = dijkstra_config_files();
            auto genesis = files.at("shelley-genesis").json();
            auto &extra = genesis.at("extraConfig");
            auto &pool = extra.at("stakePools").at("data").as_object().begin()->value();
            const auto owner = extra.at("stakeCredentials").at("data").as_object().begin()->key();
            pool.at("owners") = json::array { json::string { owner } };
            pool.at("margin") = 0.25;
            pool.at("metadata") = json::object {
                { "url", "https://example.com/pool.json" }, { "hash", std::string(64, '0') }
            };
            pool.at("relays") = json::array {
                json::object { { "single host address", json::object { { "port", 3001 }, { "IPv4", "127.0.0.1" }, { "IPv6", "::1" } } } },
                json::object { { "single host name", json::object { { "dnsName", "relay.example.com" } } } },
                json::object { { "multi host name", json::object { { "dnsName", "relays.example.com" } } } }
            };
            replace_shelley_genesis(files, json::object { genesis });
            const cardano::config embedded { configs_mock { configs_mock::map_type { files } } };
            const auto &params = embedded.shelley_initial_state.pools.begin()->second;
            expect(params.margin == rational_u64 { 1, 4 });
            expect_equal(params.owners.size(), 1ULL);
            expect_equal(params.metadata->hash.size(), 32ULL);
            expect_equal(params.relays.size(), 3ULL);
            const auto &relay = std::get<relay_addr>(params.relays.at(0).val);
            expect_equal(*relay.port, 3001);
            expect(*relay.ipv4 == ipv4_addr { buffer { uint8_vector::from_hex("7F000001") } });
            expect(*relay.ipv6 == ipv6_addr { buffer { uint8_vector::from_hex("00000000000000000000000000000001") } });
            genesis.at("initialFunds") = extra.at("initialFunds").at("data");
            genesis.at("staking").at("pools") = extra.at("stakePools").at("data");
            genesis.at("staking").at("stake") = extra.at("stakeCredentials").at("data");
            auto &legacy_pool = genesis.at("staking").at("pools").as_object().begin()->value().as_object();
            const auto pool_id = legacy_pool.at("poolId");
            const auto reward = legacy_pool.at("accountAddress");
            legacy_pool.erase("poolId");
            legacy_pool.erase("accountAddress");
            legacy_pool.emplace("publicKey", pool_id);
            legacy_pool.emplace("rewardAccount", reward);
            genesis.erase("extraConfig");
            replace_shelley_genesis(files, std::move(genesis));
            const cardano::config legacy { configs_mock { std::move(files) } };
            expect(legacy.shelley_initial_state.utxos == embedded.shelley_initial_state.utxos);
            expect(legacy.shelley_initial_state.pools == embedded.shelley_initial_state.pools);
            expect(legacy.shelley_initial_state.delegations == embedded.shelley_initial_state.delegations);
        };
        "invalid Shelley genesis injections fail during configuration loading"_test = [] {
            for (size_t fault = 0; fault < 5; ++fault) {
                auto files = dijkstra_config_files();
                auto genesis = files.at("shelley-genesis").json();
                auto &extra = genesis.at("extraConfig");
                switch (fault) {
                    case 0:
                        genesis.at("initialFunds") = extra.at("initialFunds").at("data");
                        break;
                    case 1:
                        extra.at("stakeCredentials").at("data").as_object().begin()->value() = std::string(56, '0');
                        break;
                    case 2:
                        extra.at("initialFunds").at("data").as_object().begin()->value() = std::numeric_limits<uint64_t>::max();
                        break;
                    case 3:
                        extra.at("initialFunds") = json::object { { "file", json::array { "funds.json" } }, { "hash", std::string(64, '0') } };
                        break;
                    case 4:
                        genesis.at("networkId") = "Mainnet";
                        break;
                }
                replace_shelley_genesis(files, std::move(genesis));
                expect(throws<error>([&] { const cardano::config invalid { configs_mock { std::move(files) } }; })) << fault;
            }
        };
        "Dijkstra genesis loads without activating Dijkstra rules"_test = [] {
            const configs_dir files { configs_dir::network_path("dijkstra") };
            const cardano::config network { files };
            expect_equal(network.byron_protocol_magic, 6U);
            expect_equal(network.initial_protocol_version.major, 11ULL);
            expect_equal(network.shelley_start_epoch(), 0ULL);
            expect(network.alonzo_protocol_params.ex_unit_prices.mem == rational_u64 { 577, 10000 });
            expect(network.alonzo_protocol_params.ex_unit_prices.steps == rational_u64 { 721, 10000000 });
            expect(network.dijkstra_genesis.has_value());
            if (!network.dijkstra_genesis)
                return;
            const auto &genesis = *network.dijkstra_genesis;
            expect(genesis.hash == block_hash::from_hex("ad58e282eff1f48c241faf6319f88ed54843821627a6be69470f05d7904e4601"));
            expect(genesis.parameters == files.at("dijkstra-genesis").json());
            expect_equal(genesis.leios_committee_size, 900ULL);
            expect_equal(genesis.max_endorser_block_execution_units.mem, 720000000ULL);
            expect_equal(genesis.max_endorser_block_execution_units.steps, 200000000000ULL);
            expect(genesis.leios_quorum_stake_threshold == rational_u64 { 3, 4 });
            expect(genesis.min_pool_margin == rational_u64 { 3, 200 });
            expect(genesis.ref_script_cost_multiplier == rational_u64 { 6, 5 });
            expect_equal(genesis.ref_script_cost_stride, 25600U);
            expect(!genesis.max_pledge_leverage.has_value());
            const auto &costs = files.at("dijkstra-genesis").at("plutusV4CostModel").as_array();
            expect_equal(genesis.plutus_v4_cost_model.size(), costs.size());
            for (size_t i = 0; i < costs.size(); ++i)
                expect_equal(genesis.plutus_v4_cost_model[i], json::value_to<int64_t>(costs[i]));
            cardano::config copy { network };
            cardano::config moved { std::move(copy) };
            expect(&moved.dijkstra_genesis == &network.dijkstra_genesis);
            expect(&copy.dijkstra_genesis == &network.dijkstra_genesis);
        };
        "Dijkstra genesis references and hashes are required together"_test = [] {
            for (const auto field: {"DijkstraGenesisFile", "DijkstraGenesisHash"}) {
                auto files = dijkstra_config_files();
                auto node = files.at("config").json();
                node.erase(field);
                files.at("config") = config_json { std::move(node) };
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
            }
            for (const auto path: {"missing.json", "other/dijkstra-genesis.json", "../dijkstra-genesis.json", ""}) {
                auto files = dijkstra_config_files();
                auto node = files.at("config").json();
                node.at("DijkstraGenesisFile") = path;
                files.at("config") = config_json { std::move(node) };
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
            }
            auto files = dijkstra_config_files();
            auto genesis = files.at("dijkstra-genesis").json();
            genesis.at("leiosCommitteeSize") = 901;
            // Keep the old advertised hash: tampering must fail before parsing.
            files.at("dijkstra-genesis") = config_json { std::move(genesis) };
            expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
        };
        "Dijkstra genesis parses optional leverage and rejects malformed parameters"_test = [] {
            auto files = dijkstra_config_files();
            auto genesis = files.at("dijkstra-genesis").json();
            genesis.at("maxPledgeLeverage") = 2.5;
            replace_dijkstra_genesis(files, std::move(genesis));
            const cardano::config network { configs_mock { std::move(files) } };
            expect(network.dijkstra_genesis->max_pledge_leverage == std::optional { rational_u64 { 5, 2 } });
            for (const auto field: {"leiosCommitteeSize", "plutusV4CostModel", "minPoolMargin"}) {
                auto malformed = dijkstra_config_files();
                auto data = malformed.at("dijkstra-genesis").json();
                data.at(field) = "invalid";
                replace_dijkstra_genesis(malformed, std::move(data));
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(malformed) } }; }));
            }
            for (const auto field: {"plutusV4CostModel", "refScriptCostStride", "leiosQuorumStakeThreshold"}) {
                auto malformed = dijkstra_config_files();
                auto data = malformed.at("dijkstra-genesis").json();
                if (std::string_view { field } == "plutusV4CostModel")
                    data.at(field) = json::array {};
                else if (std::string_view { field } == "refScriptCostStride")
                    data.at(field) = 0;
                else
                    data.at(field) = json::object { {"numerator", 1}, {"denominator", 0} };
                replace_dijkstra_genesis(malformed, std::move(data));
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(malformed) } }; }));
            }
        };
        "Dijkstra genesis enforces parameter widths and nullable upgrade fields"_test = [] {
            for (const auto field: { "leiosAnnouncementPeriodLength", "leiosVotePeriodLength",
                    "leiosDiffusionPeriodLength", "maxEndorserBlockReferencesSize", "maxEndorserBlockTxsSize",
                    "perasMinCandidateBlockAge", "perasBootstrapRound" }) {
                auto files = dijkstra_config_files();
                auto genesis = files.at("dijkstra-genesis").json();
                genesis.at(field) = uint64_t { 1 } << 32;
                replace_dijkstra_genesis(files, std::move(genesis));
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
            }
            for (const auto field: { "leiosCommitteeSize", "perasCertBoost", "perasTargetCommitteeSize" }) {
                auto files = dijkstra_config_files();
                auto genesis = files.at("dijkstra-genesis").json();
                genesis.at(field) = 65536;
                replace_dijkstra_genesis(files, std::move(genesis));
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
            }
            for (const auto field: { "refScriptCostMultiplier", "perasHealingFactor" }) {
                auto files = dijkstra_config_files();
                auto genesis = files.at("dijkstra-genesis").json();
                genesis.at(field) = 0;
                replace_dijkstra_genesis(files, std::move(genesis));
                expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
            }
            auto files = dijkstra_config_files();
            auto genesis = files.at("dijkstra-genesis").json();
            genesis.erase("maxPledgeLeverage");
            genesis.at("perasBootstrapRound") = nullptr;
            replace_dijkstra_genesis(files, std::move(genesis));
            const cardano::config cfg { configs_mock { std::move(files) } };
            expect(!cfg.dijkstra_genesis->max_pledge_leverage);
            expect(!cfg.dijkstra_genesis->peras_bootstrap_round);
        };
        "epoch-zero Dijkstra requires its genesis"_test = [] {
            auto files = dijkstra_config_files("musashi");
            auto node = files.at("config").json();
            node.erase("DijkstraGenesisFile");
            node.erase("DijkstraGenesisHash");
            files.at("config") = config_json { std::move(node) };
            expect(throws([&] { const cardano::config invalid { configs_mock { std::move(files) } }; }));
        };
        "Dijkstra genesis loading follows configured filenames and bytes"_test = [] {
            auto files = dijkstra_config_files();
            const cardano::config original { configs_mock { dijkstra_config_files() } };
            auto node = files.at("config").json();
            node.at("DijkstraGenesisFile") = "./renamed.json";
            node["TraceOptions"] = json::object {};
            files.at("config") = config_json { std::move(node) };
            files.emplace("renamed", config_json { files.at("dijkstra-genesis") });
            const cardano::config renamed { configs_mock { std::move(files) } };
            expect(renamed.dijkstra_genesis->hash == original.dijkstra_genesis->hash);
            expect(renamed.dijkstra_genesis->parameters == original.dijkstra_genesis->parameters);
            auto changed = dijkstra_config_files();
            auto genesis = changed.at("dijkstra-genesis").json();
            genesis.at("leiosCommitteeSize") = 901;
            replace_dijkstra_genesis(changed, std::move(genesis));
            const cardano::config respun { configs_mock { std::move(changed) } };
            expect_equal(respun.byron_protocol_magic, original.byron_protocol_magic);
            expect(respun.byron_genesis_hash == original.byron_genesis_hash);
            expect(respun.dijkstra_genesis->hash != original.dijkstra_genesis->hash);
            expect_equal(respun.dijkstra_genesis->leios_committee_size, 901ULL);
        };
        "existing networks load without Dijkstra genesis"_test = [] {
            for (const auto name: {"mainnet", "preview", "preprod", "sanchonet"}) {
                const cardano::config network { configs_dir { configs_dir::network_path(name) } };
                expect(!network.dijkstra_genesis.has_value());
            }
        };
        "public testnet genesis"_test = [] {
            for (const auto name: {"preview", "preprod"}) {
                const bool preview = std::string_view{name} == "preview";
                const configs_dir files{configs_dir::network_path(name)};
                const cardano::config network{files};
                expect_equal(network.byron_protocol_magic, preview ? 2U : 1U);
                expect_equal(network.shelley_network_id, 0);
                expect_equal(network.byron_epoch_length, preview ? 4320ULL : 21600ULL);
                expect_equal(network.byron_slots_per_chunk, network.byron_epoch_length);
                expect_equal(network.shelley_epoch_length, preview ? 86400ULL : 432000ULL);
                expect_equal(network.shelley_security_param, preview ? 432ULL : 2160ULL);
                expect_equal(network.initial_protocol_version.major, preview ? 6ULL : 0ULL);
                expect_equal(network.shelley_start_known(), preview);
                const auto start = std::chrono::system_clock::time_point{
                    std::chrono::seconds{network.byron_start_time + (preview ? 86400 : 20)}
                };
                const auto slot = cardano::slot::from_time(start, network);
                expect_equal(static_cast<uint64_t>(slot), preview ? 86400ULL : 1ULL);
                expect_equal(slot.unixtime(), network.byron_start_time + (preview ? 86400 : 20));
                expect_equal(network.byron_utxos.size(), 8);
                uint64_t balance = 0;
                for (const auto &[id, output]: network.byron_utxos)
                    balance += output.coin;
                expect_equal(balance, 30'000'000'000'000'000ULL);
            }
        };
        "Shelley boundary overrides and reset"_test = [] {
            for (const auto name: {"mainnet", "preview", "preprod"}) {
                const configs_dir files{configs_dir::network_path(name)};
                const cardano::config network{files};
                const bool known = std::string_view{name} != "preprod";
                const uint64_t default_epoch = std::string_view{name} == "mainnet" ? 208 : 0;
                const auto check_default = [&] {
                    expect_equal(network.shelley_start_known(), known);
                    if (known) {
                        expect_equal(network.shelley_start_epoch(), default_epoch);
                    } else {
                        expect(throws<error>([&] { network.shelley_start_slot(); }));
                        expect(throws<error>([&] { network.shelley_start_epoch(); }));
                        expect(throws<error>([&] { network.shelley_start_time(); }));
                        const auto epoch = std::numeric_limits<uint64_t>::max() / network.byron_epoch_length;
                        expect_equal(static_cast<uint64_t>(slot::from_epoch(epoch, network)), epoch * network.byron_epoch_length);
                        const slot byron{network.byron_epoch_length + 1, network};
                        expect_equal(byron.epoch(), 1);
                        expect_equal(byron.epoch_slot(), 1);
                        expect_equal(byron.unixtime(), network.byron_start_time + (network.byron_epoch_length + 1) * network.byron_slot_duration);
                    }
                };
                check_default();
                for (const uint64_t epoch: {0ULL, 123ULL}) {
                    network.set_shelley_start_epoch(epoch);
                    expect(network.shelley_start_known());
                    expect_equal(network.shelley_start_epoch(), epoch);
                    const slot boundary{epoch * network.byron_epoch_length, network};
                    expect_equal(boundary.epoch(), epoch);
                    expect_equal(boundary.epoch_slot(), 0);
                    expect_equal(boundary.unixtime(), network.byron_start_time + boundary * network.byron_slot_duration);
                    network.reset_shelley_start_epoch();
                    check_default();
                }
            }
        };
        "Shelley boundary overflow"_test = [&] {
            const cardano::config network{cfg};
            const auto max_epoch = (std::numeric_limits<uint64_t>::max() - network.byron_start_time)
                / network.byron_slot_duration / network.byron_epoch_length;
            network.set_shelley_start_epoch(max_epoch);
            expect_equal(network.shelley_start_epoch(), max_epoch);
            expect_equal(network.shelley_start_time(), network.byron_start_time + max_epoch * network.byron_epoch_length * network.byron_slot_duration);
            expect(throws<error>([&] { network.set_shelley_start_epoch(max_epoch + 1); }));
            expect(throws<error>([&] {
                network.set_shelley_start_epoch(std::numeric_limits<uint64_t>::max() / network.byron_epoch_length + 1);
            }));
            expect_equal(network.shelley_start_epoch(), max_epoch);
        };
        "Shelley boundary defaults require both mainnet genesis hashes"_test = [] {
            const configs_dir mainnet{configs_dir::network_path("mainnet")};
            for (const auto &[era, field]: {std::pair{"Byron", "startTime"}, {"Shelley", "updateQuorum"}, {"Conway", "committeeMinSize"}}) {
                auto node = mainnet.at("config").json();
                const auto name = std::filesystem::path{json::value_to<std::string>(node.at(fmt::format("{}GenesisFile", era)))}.stem().string();
                auto genesis = mainnet.at(name).json();
                genesis.at(field) = json::value_to<uint64_t>(genesis.at(field)) + 1;
                configs_mock::map_type files;
                files.emplace(name, config_json{std::move(genesis)});
                const auto &modified = files.at(name);
                const auto hash = std::string_view{era} == "Byron"
                    ? crypto::blake2b::digest<block_hash>(json::serialize_canon(modified.json()))
                    : crypto::blake2b::digest<block_hash>(modified.bytes());
                node.at(fmt::format("{}GenesisHash", era)) = fmt::format("{}", hash);
                files.emplace("config", config_json{std::move(node)});
                for (const auto file: {"byron-genesis", "shelley-genesis", "alonzo-genesis", "conway-genesis"})
                    files.try_emplace(file, mainnet.at(file));
                const cardano::config network{configs_mock{std::move(files)}};
                const bool known = std::string_view{era} == "Conway";
                expect_equal(network.shelley_start_known(), known);
                if (known)
                    expect_equal(network.shelley_start_epoch(), 208);
            }
        };
        "mainnet genesis hashes"_test = [&] {
            expect(cfg.byron_genesis_hash == block_hash::from_hex("5f20df933584822601f9e3f8c024eb5eb252fe8cefb24d1317dc3d432e940ebb"));
            expect(cfg.shelley_genesis_hash == block_hash::from_hex("1a3be38bcbb7911969283716ad7aa550250226b76a61fc51cc9a9a35d9276d81"));
            expect(cfg.alonzo_genesis_hash == block_hash::from_hex("7e94a15f55d1e82d10f09203fa1d40f8eede58fd8066542cf6566008068ed874"));
            expect(cfg.conway_genesis_hash == block_hash::from_hex("15a199f895e461ec0ffc6dd4e4028af28a492ab4e806d39cb674c88f7643ef62"));
        };
        "mainnet utxo balances"_test = [&] {
            const auto &utxos = cfg.byron_utxos;
            expect_equal(14505, utxos.size());
            expect(utxos.contains(tx_out_ref { tx_hash::from_hex("000F09675EF28CD358039CDAD71CF1FBDB35BE5B80EED98E296B6DC8F0718D7D"), 0 }));
            expect(utxos.contains(tx_out_ref { tx_hash::from_hex("62F199A14F352004239E1F96302C15ABE38554D53E8F0088508AC9CDE9C10EC9"), 0 }));
            expect(utxos.contains(tx_out_ref { tx_hash::from_hex("8E624C6A36DC1C84B8CD85D12585EF0DA565FA7166CB5F41BE9C5F183B07F95A"), 0 }));
            expect(utxos.contains(tx_out_ref { tx_hash::from_hex("DCE0CA2A40603CC2395CD7E348FBBF91A9D5A83E54597D1095486A2307B4CAB2"), 0 }));
        };
        "plutus cost models"_test = [&] {
            expect(cfg.plutus_all_cost_models.at(0).size() == 166);
            expect(cfg.conway_protocol_params.plutus_cost_models.at(2).size() == 251);
            expect(cfg.conway_constitution.policy_id.has_value());
        };
        "byron issuers"_test = [&] {
            static std::set<vkey> orig_issuers {
                vkey::from_hex("0BDB1F5EF3D994037593F2266255F134A564658BB2DF814B3B9CEFB96DA34FA9"),
                vkey::from_hex("1BC97A2FE02C297880CE8ECFD997FE4C1EC09EE10FEEEE9F686760166B05281D"),
                vkey::from_hex("26566E86FC6B9B177C8480E275B2B112B573F6D073F9DEEA53B8D99C4ED976B3"),
                vkey::from_hex("50733161FDAFB6C8CB6FAE0E25BDF9555105B3678EFB08F1775B9E90DE4F5C77"),
                vkey::from_hex("993A8F056D2D3E50B0AC60139F10DF8F8123D5F7C4817B40DAC2B5DD8AA94A82"),
                vkey::from_hex("9A6FA343C8C6C36DE1A3556FEB411BFDF8708D5AF88DE8626D0FC6BFA4EEBB6D"),
                vkey::from_hex("D2965C869901231798C5D02D39FCA2A79AA47C3E854921B5855C82FD14708915"),
            };
            expect_equal(orig_issuers.size(), cfg.byron_issuers.size());
            for (const auto &vk: orig_issuers)
                expect(cfg.byron_issuers.contains(vk));
        };
        "shared immutable data"_test = [&] {
            cardano::config copy { cfg };
            expect(&copy.byron_utxos == &cfg.byron_utxos);
            expect(&copy.shelley_protocol_params == &cfg.shelley_protocol_params);
            copy.set_shelley_start_epoch(123);
            expect_equal(uint64_t { 123 }, copy.shelley_start_epoch());
            expect(copy.shelley_start_epoch() != cfg.shelley_start_epoch());

            cardano::config moved { std::move(copy) };
            expect(&moved.byron_utxos == &cfg.byron_utxos);
            expect_equal(uint64_t { 123 }, moved.shelley_start_epoch());
            expect(&copy.byron_utxos == &cfg.byron_utxos);

            cardano::config assigned { cfg };
            assigned = std::move(moved);
            expect(&assigned.byron_utxos == &cfg.byron_utxos);
            expect_equal(uint64_t { 123 }, assigned.shelley_start_epoch());
        };
    };
};
