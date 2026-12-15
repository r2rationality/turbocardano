/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/network/chain-source.hpp>
#include <turbo/chunk-registry.hpp>
#include <turbo/common/test.hpp>
#include <turbo/index/tx.hpp>
#include <turbo/storage/test.hpp>
#include <turbo/sync/mocks.hpp>

namespace {
    using namespace turbo;
    using namespace turbo::sync;

    std::vector<cardano::point> snapshot_points(const chunk_registry &cr)
    {
        std::vector<cardano::point> points;
        for (const auto &snap: cr.validator().snapshots() | std::views::reverse)
            points.emplace_back(cr.find_block_by_offset(snap.end_offset - 1).point());
        return points;
    }
}

suite validator_suite = [] {
    "validator"_test = [] {
        "Dijkstra Praos imports, rollback and restart in both validation modes"_test = [] {
            using namespace cardano;
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "dijkstra-validator" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vrf_sk = vrf03_create_sk_from_seed(seed);
            const auto pool_id = fmt::format("{}", crypto::blake2b::digest<pool_hash>(crypto::ed25519::extract_vk(sk)));
            const configs_dir source { configs_dir::network_path("dijkstra") };
            configs_mock::map_type files {};
            for (const auto name: { "config", "byron-genesis", "shelley-genesis", "alonzo-genesis", "conway-genesis", "dijkstra-genesis" })
                files.emplace(name, config_json { source.at(name) });
            auto genesis = files.at("shelley-genesis").json();
            genesis.at("activeSlotsCoeff") = 1.0;
            genesis.at("securityParam") = 2;
            genesis.at("protocolParams").at("protocolVersion") = json::object { { "major", 12 }, { "minor", 0 } };
            auto &extra = genesis.at("extraConfig");
            auto &pools = extra.at("stakePools").at("data").as_object();
            auto pool = pools.begin()->value();
            pool.at("poolId") = pool_id;
            pool.at("vrf") = fmt::format("{}", crypto::blake2b::digest<vrf_vkey>(vrf03_extract_vk(vrf_sk)));
            pools.clear();
            pools.emplace(pool_id, std::move(pool));
            for (auto &entry: extra.at("stakeCredentials").at("data").as_object())
                entry.value() = pool_id;
            files.at("shelley-genesis") = config_json { std::move(genesis) };
            auto node = files.at("config").json();
            node["TestDijkstraHardForkAtEpoch"] = 0;
            node.at("ShelleyGenesisHash") = fmt::format("{}", crypto::blake2b::digest<block_hash>(files.at("shelley-genesis").bytes()));
            files.at("config") = config_json { std::move(node) };
            const configs_mock configs { std::move(files) };
            const cardano::config cfg { configs };
            block_producer producer { sk, seed, vrf_sk };
            producer.prev_hash = cfg.byron_genesis_hash;
            producer.vrf_nonce = cfg.shelley_genesis_hash;
            producer.slots_per_kes_period = cfg.shelley_slots_per_kes_period;
            uint8_vector bytes {};
            std::vector<point> points {};
            for (size_t i = 0; i < 12; ++i) {
                producer.height = i;
                producer.slot = i * 2;
                const auto raw = producer.empty_dijkstra_cbor();
                const parsed_block parsed { raw, cfg };
                bytes << raw;
                producer.prev_hash = parsed.blk->hash();
                points.emplace_back(point { parsed.blk->hash(), producer.slot, producer.height, bytes.size() });
            }
            for (const auto mode: { validator::validation_mode::full, validator::validation_mode::turbo }) {
                const file::tmp_directory dir { "validator-dijkstra-modes" };
                file_remover remover;
                const chunk_registry_settings_t settings { .continuous=true, .ccfg=cfg, .fr=remover, .validation=mode };
                {
                    chunk_registry cr { dir.path(), settings };
                    expect_equal(cr.validator().state().utxos().size(), 2ULL);
                    expect_equal(cr.validator().state().utxo_balance(), 30'000'000'900'000'000ULL);
                    expect_equal(cr.validator().state().pool_stake_dist().at(pool_hash::from_hex(pool_id)).active_stake, 900'000'000ULL);
                    cr.accept_anything_or_throw({}, points.back(), [&] { cr.add_buffer(0, uint8_vector { bytes }); });
                    expect_equal(cr.valid_end_offset(), bytes.size());
                    cr.save_state();
                    expect(fatal(!cr.validator().snapshots().empty()));
                    if (mode == validator::validation_mode::full)
                        expect(cr.validator().snapshots().rbegin()->full_validation);
                    else
                        expect(cr.core_tip().has_value());
                }
                {
                    chunk_registry cr { dir.path(), settings };
                    expect_equal(cr.tip(), optional_point { points.back() });
                    if (mode == validator::validation_mode::turbo) {
                        expect(cr.validation(validator::validation_mode::full) == mode);
                        expect_equal(cr.valid_end_offset(), bytes.size());
                        cr.save_state();
                        expect(cr.validator().snapshots().rbegin()->full_validation);
                        cr.validation(mode);
                    }
                    cr.truncate(points.at(10));
                    const auto accepted = cr.tip();
                    producer.height = 11;
                    producer.slot = 22;
                    producer.prev_hash = accepted->hash;
                    producer.vrf_nonce = cardano::vrf_nonce {};
                    expect(throws([&] {
                        cr.accept_anything_or_throw(accepted, points.back(), [&] {
                            cr.add_buffer(accepted->end_offset, producer.empty_dijkstra_cbor());
                        });
                    }));
                    expect_equal(cr.tip(), accepted);
                    producer.vrf_nonce = cfg.shelley_genesis_hash;
                    producer.op_seq_no = 2;
                    expect(throws([&] {
                        cr.accept_anything_or_throw(accepted, points.back(), [&] {
                            cr.add_buffer(accepted->end_offset, producer.empty_dijkstra_cbor());
                        });
                    }));
                    producer.op_seq_no = 0;
                    expect_equal(cr.tip(), accepted);
                    cr.save_state();
                }
                {
                    auto full_settings = settings;
                    full_settings.validation = validator::validation_mode::full;
                    chunk_registry cr { dir.path(), full_settings };
                    expect_equal(cr.tip(), optional_point { points.at(10) });
                    cr.save_state();
                    expect(fatal(!cr.validator().snapshots().empty()));
                    expect(cr.validator().snapshots().rbegin()->full_validation);
                }
            }
        };
        "failed Full mode promotion restores the previous state and mode"_test = [] {
            const auto chain = gen_chain({ .height=1 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "mode-promotion" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            uint8_vector address { 0x61 };
            address << crypto::blake2b::digest<key_hash>(crypto::ed25519::extract_vk(sk));
            block_producer block { sk, seed, vrf03_create_sk_from_seed(seed) };
            block.prev_hash = chain.cardano_cfg.byron_genesis_hash;
            block.txs.push_back({ {}, {{address, 1}} });
            const auto bytes = block.cbor();
            const parsed_block parsed { bytes, chain.cardano_cfg };
            const point tip { parsed.blk->hash(), 0, 0, bytes.size() };
            const file::tmp_directory dir { "validator-mode-promotion" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t {
                .validate_vrf=false, .continuous=true, .ccfg=chain.cardano_cfg, .validation=validator::validation_mode::none
            } };
            cr.accept_anything_or_throw({}, tip, [&] { cr.add_buffer(0, uint8_vector { bytes }); });
            cr.save_state();
            cardano::ledger::state expected { chain.cardano_cfg };
            cr.validator().load_snapshot(expected, *cr.validator().snapshots().rbegin());
            expect(throws([&] { cr.validation(validator::validation_mode::full); }));
            expect_equal(cr.tip(), optional_point { tip });
            expect(cr.validator().state() == expected);
            expect(cr.validation(validator::validation_mode::none) == validator::validation_mode::none);
            cr.truncate({});
            cr.validation(validator::validation_mode::full);
            cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, uint8_vector { chain.data }); });
            expect_equal(cr.valid_end_offset(), chain.data.size());
        };
        static std::string data_dir { "tmp/validator" };
        "success"_test = [&] {
            std::filesystem::remove_all(data_dir);
            const std::string chunk1_name { "chunk1.chunk" };
            const auto chunk1_path = fmt::format("{}/{}", data_dir, chunk1_name);
            const auto chain1 = gen_chain();
            zstd::write(chunk1_path, chain1.data);
            chunk_registry cr { data_dir, chunk_registry_settings_t { .ccfg=cardano::config { chain1.cfg } } };
            expect_equal(cr.valid_end_offset(), 0);
            const auto ex_ptr = cr.accept_progress({}, *chain1.tip, [&] {
                cr.add_file(0, chunk1_path);
            });
            expect(!ex_ptr);
            expect(cr.valid_end_offset() == chain1.data.size()) << cr.valid_end_offset();
        };
        "snapshots count blocks starting at height zero"_test = [] {
            const file::tmp_directory dir { "validator-zero-height-snapshot" };
            const auto chain = gen_chain({ .height=2 });
            const cardano::config cfg { chain.cfg };
            size_t offset = 0;
            for (size_t i = 0; i < chain.blocks.size(); ++i) {
                chunk_registry cr { dir.path(), chunk_registry_settings_t { .ccfg=cfg } };
                expect_equal(cr.num_blocks(), i);
                expect_equal(cr.valid_end_offset(), offset);
                const auto bytes = chain.blocks.at(i)->blk.raw();
                cr.accept_anything_or_throw(cr.tip(), *chain.tip, [&] {
                    cr.add_buffer(offset, uint8_vector { bytes });
                });
                offset += bytes.size();
                cr.save_state();
                cardano::ledger::state saved { cr.config() };
                expect(fatal(!cr.validator().snapshots().empty()));
                expect_equal(cr.validator().snapshots().rbegin()->last_slot, chain.blocks.at(i)->blk->slot());
                cr.validator().load_snapshot(saved, *cr.validator().snapshots().rbegin());
                expect_equal(saved.last_slot(), chain.blocks.at(i)->blk->slot());
                const auto subchains = saved.set_subchains({});
                expect(fatal(subchains.size() == 1));
                expect_equal(subchains.begin()->second.num_blocks, i + 1);
                expect_equal(subchains.begin()->second.valid_blocks, i + 1);
            }
            chunk_registry reloaded { dir.path(), chunk_registry_settings_t { .ccfg=cfg } };
            expect_equal(reloaded.num_blocks(), chain.blocks.size());
            expect_equal(reloaded.valid_end_offset(), offset);
        };
        "full, turbo and block imports produce the same state"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            const file::tmp_directory baseline_dir { "validator-shared-baseline" };
            chunk_registry baseline { baseline_dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg } };
            baseline.validation(validator::validation_mode::none);
            baseline.accept_anything_or_throw({}, *chain.tip, [&] { baseline.add_buffer(0, uint8_vector { chain.data }); });
            for (const auto mode: { validator::validation_mode::full, validator::validation_mode::turbo }) {
                const file::tmp_directory dir { "validator-shared-batch" };
                chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg } };
                if (mode == validator::validation_mode::turbo) {
                    cr.accept_anything_or_throw({}, *chain.tip, [&] {
                        cr.add_buffer(0, uint8_vector { chain.blocks.front()->blk.raw() });
                    });
                    cr.save_state();
                }
                cr.validation(mode);
                const auto start_offset = cr.num_bytes();
                cr.accept_anything_or_throw(cr.tip(), *chain.tip, [&] {
                    size_t offset = 0;
                    for (const auto &block: chain.blocks) {
                        const auto bytes = block->blk.raw();
                        if (offset >= start_offset)
                            cr.add_buffer(offset, uint8_vector { bytes });
                        offset += bytes.size();
                    }
                });
                expect_equal(cr.tip(), baseline.tip());
                if (mode == validator::validation_mode::turbo) {
                    baseline.save_state();
                    cardano::ledger::state expected { chain.cardano_cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                    baseline.validator().load_snapshot(expected, *baseline.validator().snapshots().rbegin());
                    expect(cr.validator().state() == expected);
                    expect_equal(cr.validator().snapshots().rbegin()->end_offset, cr.num_bytes());
                    expect(cr.validator().snapshots().at_offset(start_offset) != nullptr);
                } else {
                    expect(cr.validator().state() == baseline.validator().state());
                }
            }
            const file::tmp_directory dir { "validator-shared-blocks" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg } };
            for (const auto &block: chain.blocks)
                cr.accept_anything_or_throw(cr.tip(), *chain.tip, [&] {
                    cr.add_buffer(cr.num_bytes(), uint8_vector { block->blk.raw() });
                });
            expect(cr.validator().state() == baseline.validator().state());
        };
        "witness failure restores the shared state"_test = [] {
            const auto chain = gen_chain({ .height=1 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vk = crypto::ed25519::extract_vk(sk);
            block_producer block { sk, seed, vrf03_create_sk_from_seed(seed) };
            block.prev_hash = chain.cardano_cfg.byron_genesis_hash;
            block.vrf_nonce = chain.cardano_cfg.shelley_genesis_hash;
            block.txs.push_back({ { { {}, 0, sk, vk } }, {} });
            const file::tmp_directory dir { "validator-shared-failure" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg } };
            expect(throws([&] {
                cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, block.cbor()); });
            }));
            expect_equal(cr.validator().state().end_offset(), 0);
            expect(cr.validator().snapshots().empty());
            expect(cr.empty());
            cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, uint8_vector { chain.data }); });
            expect_equal(cr.valid_end_offset(), chain.data.size());
        };
        "turbo transport failures checkpoint each committed prefix"_test = [] {
            const auto chain = gen_chain({ .height=2 });
            const file::tmp_directory dir { "validator-transport-checkpoints" };
            const chunk_registry_settings_t settings { .validate_vrf=false, .ccfg=chain.cardano_cfg };
            progress_point target { *chain.tip };
            // Stay outside the security window so normal cadence cannot create a snapshot.
            target.height = chain.tip->height + chain.cardano_cfg.shelley_security_param + 1;
            size_t offset = 0;
            {
                chunk_registry cr { dir.path(), settings };
                cr.validation(validator::validation_mode::turbo);
                for (const auto &block: chain.blocks) {
                    const auto start_offset = offset;
                    const auto bytes = block->blk.raw();
                    const auto failure = cr.accept_progress(cr.tip(), target, [&] {
                        cr.add_buffer(start_offset, uint8_vector { bytes });
                        throw error { "injected transport failure" };
                    });
                    expect(fatal(static_cast<bool>(failure)));
                    try {
                        std::rethrow_exception(failure);
                    } catch (const std::exception &ex) {
                        expect_equal(std::string { ex.what() }, std::string { "injected transport failure" });
                    }
                    offset += bytes.size();
                    expect_equal(cr.valid_end_offset(), offset);
                    expect(fatal(!cr.validator().snapshots().empty()));
                    expect_equal(cr.validator().snapshots().rbegin()->end_offset, offset);
                    if (start_offset)
                        expect(cr.validator().snapshots().at_offset(start_offset) != nullptr);
                }
            }
            chunk_registry reloaded { dir.path(), settings };
            expect_equal(reloaded.tip(), chain.tip);
            expect_equal(reloaded.validator().state().end_offset(), offset);
            expect(fatal(!reloaded.validator().snapshots().empty()));
            expect_equal(reloaded.validator().snapshots().rbegin()->end_offset, offset);
        };
        "deferred failure commits a local prefix or restores the original state"_test = [] {
            const auto chain = gen_chain({ .height=1 });
            auto start = *chain.tip;
            start.end_offset = chain.data.size();
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view{"1"});
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            uint8_vector address{0x61};
            address << crypto::blake2b::digest<key_hash>(crypto::ed25519::extract_vk(sk));
            for (const auto [fail_first, fail_recovery]: { std::pair{true, false}, {false, false}, {false, true} }) {
                const file::tmp_directory dir{"validator-prefix-recovery"};
                file_remover remover;
                const chunk_registry_settings_t settings{ .validate_vrf=false, .ccfg=chain.cardano_cfg, .fr=remover };
                std::vector<uint8_vector> blocks;
                auto target = start;
                auto prefix = target;
                block_producer block{sk, seed, vrf03_create_sk_from_seed(seed)};
                block.vrf_nonce = chain.cardano_cfg.shelley_genesis_hash;
                for (uint64_t height = 1; height <= (fail_first ? 1U : 2U); ++height) {
                    block.height = height;
                    block.slot = height * chain.cardano_cfg.shelley_epoch_length;
                    block.prev_hash = target.hash;
                    if (fail_first || height == 2)
                        block.txs.push_back({ {}, {{address, 1}} });
                    blocks.emplace_back(block.cbor());
                    const parsed_block parsed{blocks.back(), chain.cardano_cfg};
                    prefix = target;
                    target = point{parsed.blk->hash(), block.slot, height, target.end_offset + blocks.back().size()};
                }
                const auto expected = fail_recovery ? start : prefix;
                {
                    chunk_registry cr{dir.path(), settings};
                    cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, uint8_vector{chain.data}); });
                    cr.save_state();
                    cr.validation(validator::validation_mode::turbo);
                    bool recovery_attempted = false;
                    chunk_processor observer{
                        .truncate=[&](const auto &tip, bool track) {
                            if (!track && tip == prefix)
                                recovery_attempted = true;
                        },
                        .stage_tx=[&] {
                            if (fail_recovery)
                                throw error{"injected prefix recovery failure"};
                        }
                    };
                    cr.register_processor(observer);
                    const auto failure = cr.accept_progress(cr.tip(), target, [&] {
                        auto offset = cr.num_bytes();
                        for (const auto &bytes: blocks) {
                            cr.add_buffer(offset, uint8_vector{bytes});
                            offset += bytes.size();
                        }
                        throw error{"transport failure before deferred validation"};
                    });
                    cr.remove_processor(observer);
                    expect(throws<validator::deferred_validation_error>([&] {
                        if (failure)
                            std::rethrow_exception(failure);
                    }));
                    expect_equal(recovery_attempted, !fail_first);
                    expect_equal(cr.tip(), optional_point{expected});
                    expect_equal(cr.valid_end_offset(), expected.end_offset);
                    expect(cr.validator().state().utxos().empty());
                    expect(!cr.tx());
                }
                const auto snapshot_path = std::filesystem::path{dir.path()} / "validate"
                    / fmt::format("ledger-{:013}.bin", expected.end_offset);
                const auto saved_time = std::filesystem::file_time_type::clock::now() - std::chrono::hours{24};
                std::filesystem::last_write_time(snapshot_path, saved_time);
                const auto snapshot_time = std::filesystem::last_write_time(snapshot_path);
                chunk_registry reloaded{dir.path(), settings};
                expect_equal(reloaded.tip(), optional_point{expected});
                expect_equal(reloaded.validator().state().end_offset(), expected.end_offset);
                expect(reloaded.validator().state().utxos().empty());
                expect(std::filesystem::last_write_time(snapshot_path) == snapshot_time);
            }
        };
        "Full validation failures commit only a validated prefix and survive restart"_test = [] {
            const auto chain = gen_chain({ .height=2 });
            auto prefix = *chain.tip;
            prefix.end_offset = chain.data.size();
            const point start { chain.blocks.front()->blk->hash(), chain.blocks.front()->blk->slot(),
                chain.blocks.front()->blk->height(), chain.blocks.front()->blk.raw().size() };
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vk = crypto::ed25519::extract_vk(sk);
            struct scenario {
                bool committed_start = false;
                bool fail_first = false;
                bool fail_consensus = false;
                bool fail_recovery = false;
                bool drain_failure = false;
            };
            for (const auto test: { scenario {}, scenario { .committed_start=true },
                    scenario { .fail_first=true }, scenario { .fail_consensus=true },
                    scenario { .committed_start=true, .fail_recovery=true }, scenario { .drain_failure=true } }) {
                const file::tmp_directory dir { "validator-full-prefix-recovery" };
                const file::tmp_directory baseline_dir { "validator-full-prefix-baseline" };
                const chunk_registry_settings_t settings {
                    .continuous=true, .ccfg=chain.cardano_cfg, .validation=validator::validation_mode::full
                };
                const optional_point expected = test.fail_first ? optional_point {}
                    : optional_point { test.fail_recovery ? start : prefix };
                chunk_registry baseline { baseline_dir.path(), settings };
                cardano::ledger::state expected_state { chain.cardano_cfg };
                if (expected) {
                    baseline.accept_anything_or_throw({}, *expected, [&] {
                        baseline.add_buffer(0, uint8_vector { static_cast<buffer>(chain.data).subbuf(0, expected->end_offset) });
                    });
                    // The legacy mock uses PV0 with Babbage blocks; compare checkpoint states consistently.
                    baseline.save_state();
                    const auto *snap = baseline.validator().snapshots().at_offset(expected->end_offset);
                    expect(fatal(snap != nullptr));
                    baseline.validator().load_snapshot(expected_state, *snap);
                }
                block_producer block { sk, seed, vrf03_create_sk_from_seed(seed) };
                block.height = test.fail_first ? 0 : 2;
                block.slot = test.fail_first ? 0 : chain.cardano_cfg.shelley_epoch_length;
                block.prev_hash = test.fail_first ? chain.cardano_cfg.byron_genesis_hash : prefix.hash;
                block.vrf_nonce = test.fail_consensus ? cardano::vrf_nonce {} : chain.cardano_cfg.shelley_genesis_hash;
                if (!test.fail_consensus)
                    block.txs.push_back({ { { {}, 0, sk, vk } }, {} });
                const auto bytes = block.cbor();
                const parsed_block parsed { bytes, chain.cardano_cfg };
                progress_point target { point { parsed.blk->hash(), block.slot, block.height,
                    (test.fail_first ? 0 : prefix.end_offset) + bytes.size() } };
                target.height = block.height + chain.cardano_cfg.shelley_security_param + 1;
                {
                    chunk_registry cr { dir.path(), settings };
                    if (test.committed_start) {
                        cr.accept_anything_or_throw({}, start, [&] {
                            cr.add_buffer(0, uint8_vector { chain.blocks.front()->blk.raw() });
                        });
                        cr.save_state();
                    }
                    bool recovery_attempted = false;
                    chunk_processor observer {
                        .truncate=[&](const auto &tip, bool track) {
                            if (!track && tip == optional_point { prefix })
                                recovery_attempted = true;
                        },
                        .stage_tx=[&] {
                            if (test.fail_recovery)
                                throw error("injected Full prefix recovery failure");
                        }
                    };
                    cr.register_processor(observer);
                    const auto failure = cr.accept_progress(cr.tip(), target, [&] {
                        if (!test.fail_first) {
                            const auto offset = cr.num_bytes();
                            cr.add_buffer(offset, uint8_vector { static_cast<buffer>(chain.data).subbuf(offset) });
                        }
                        cr.add_buffer(cr.num_bytes(), uint8_vector { bytes });
                        if (test.drain_failure) {
                            expect(throws([&] {
                                cr.sched().process(true);
                                const_cast<validator::incremental &>(cr.validator()).flush();
                            }));
                            block.prev_hash = parsed.blk->hash();
                            ++block.height;
                            block.slot += chain.cardano_cfg.shelley_epoch_length;
                            block.txs.clear();
                            cr.add_buffer(cr.num_bytes(), block.cbor());
                        }
                    });
                    cr.remove_processor(observer);
                    expect(static_cast<bool>(failure));
                    expect_equal(recovery_attempted, !test.fail_first);
                    expect_equal(cr.tip(), expected);
                    expect_equal(cr.valid_end_offset(), expected ? expected->end_offset : 0);
                    expect(!cr.tx());
                    if (expected) {
                        const auto *snap = cr.validator().snapshots().at_offset(expected->end_offset);
                        expect(fatal(snap != nullptr));
                        expect(snap->full_validation);
                        cardano::ledger::state actual_state { chain.cardano_cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                        cr.validator().load_snapshot(actual_state, *snap);
                        expect(actual_state == expected_state);
                    } else
                        expect(cr.validator().state() == expected_state);
                }
                std::optional<std::filesystem::file_time_type> saved_time;
                const auto snapshot_path = std::filesystem::path { dir.path() } / "validate"
                    / fmt::format("ledger-{:013}.bin", expected ? expected->end_offset : 0);
                if (expected) {
                    std::filesystem::last_write_time(snapshot_path,
                        std::filesystem::file_time_type::clock::now() - std::chrono::hours { 24 });
                    saved_time = std::filesystem::last_write_time(snapshot_path);
                }
                chunk_registry reloaded { dir.path(), settings };
                expect_equal(reloaded.tip(), expected);
                expect(reloaded.validator().state() == expected_state);
                if (saved_time)
                    expect(std::filesystem::last_write_time(snapshot_path) == *saved_time);
            }
        };
        "maintenance reconstructs a missing ledger with the full-validation result"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            for (const bool continuous: { false, true }) {
                const file::tmp_directory dir { "validator-turbo-reconstruction" };
                file_remover remover;
                const chunk_registry_settings_t settings {
                    .continuous=continuous, .ccfg=chain.cardano_cfg, .fr=remover
                };
                cardano::ledger::state expected { chain.cardano_cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                cardano::optional_point target;
                {
                    chunk_registry cr { dir.path(), settings };
                    cr.validation(validator::validation_mode::full);
                    cr.accept_anything_or_throw({}, *chain.tip, [&] {
                        cr.add_buffer(0, uint8_vector { chain.data });
                    });
                    cr.save_state();
                    target = cr.tip();
                    cr.validator().load_snapshot(expected, *cr.validator().snapshots().rbegin());
                }
                // Retain stored blocks/indexes but leave no usable ledger snapshot.
                json::save_pretty(dir.path() + "/validate/state.json", json::array {});
                chunk_registry recovered { dir.path(), settings };
                expect_equal(recovered.tip(), target);
                expect_equal(recovered.valid_end_offset(), target->end_offset);
                expect(recovered.validation(validator::validation_mode::none)
                    == (continuous ? validator::validation_mode::full : validator::validation_mode::none));
                expect(fatal(!recovered.validator().snapshots().empty()));
                cardano::ledger::state actual { chain.cardano_cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                recovered.validator().load_snapshot(actual, *recovered.validator().snapshots().rbegin());
                expect(actual == expected);
            }
        };
        "snapshots recover a newer stored tail in either mode"_test = [] {
            for (const bool continuous: { false, true }) {
                const file::tmp_directory dir { "validator-live-recovery" };
                const auto chain = gen_chain({ .height=3 });
                const cardano::config cfg { chain.cfg };
                file_remover remover;
                cardano::optional_point snapshot_tip, rollback_tip, final_tip;
                const auto split = chain.blocks.front()->blk.raw().size();
                {
                    chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=continuous, .ccfg=cfg, .fr=remover } };
                    cr.accept_anything_or_throw({}, *chain.tip, [&] {
                        cr.add_buffer(0, uint8_vector { static_cast<buffer>(chain.data).subbuf(0, split) });
                    });
                    snapshot_tip = cr.tip();
                    expect(cr.validator().snapshots().empty());
                    cr.save_state();
                    cr.accept_anything_or_throw(snapshot_tip, *chain.tip, [&] {
                        cr.add_buffer(split, uint8_vector { static_cast<buffer>(chain.data).subbuf(split) });
                    });
                    cr.before_commit({});
                    final_tip = cr.tip();
                    rollback_tip = cr.find_block_by_slot(chain.blocks.at(1)->blk->slot()).point();
                    expect_equal(cr.validator().snapshots().rbegin()->end_offset, split);
                    // Snapshot boundaries need not remain chunk boundaries.
                    cr.repack();
                }
                // Recover from an index behind the ledger.
                json::save_pretty(dir.path() + "/index/state.json", json::array {});
                {
                    chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=continuous, .ccfg=cfg, .fr=remover } };
                    expect_equal(cr.tip(), final_tip);
                    expect_equal(cr.indexer().slices().back().end_offset(), final_tip->end_offset);
                    cr.save_state();
                    cr.truncate(rollback_tip);
                    expect_equal(cr.tip(), rollback_tip);
                }
                {
                    chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=continuous, .ccfg=cfg, .fr=remover } };
                    expect_equal(cr.tip(), rollback_tip);
                    expect_equal(cr.valid_end_offset(), rollback_tip->end_offset);
                    const auto accepted = cr.tip();
                    cr.before_commit([] { throw error("injected witness failure"); });
                    expect(throws([&] {
                        cr.accept_anything_or_throw(accepted, *chain.tip, [&] {
                            cr.add_buffer(accepted->end_offset,
                                uint8_vector { static_cast<buffer>(chain.data).subbuf(accepted->end_offset) });
                        });
                    }));
                    cr.before_commit({});
                    expect_equal(cr.tip(), accepted);
                    cr.maintenance();
                    expect_equal(cr.tip(), accepted);
                }
            }
        };
        "state saves merge closed chunks and preserve pinned views"_test = [] {
            const file::tmp_directory dir { "validator-save-repack" };
            const auto chain = gen_chain({ .height=1 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            block_producer block { crypto::ed25519::create_sk_from_seed(seed), seed, vrf03_create_sk_from_seed(seed) };
            block.prev_hash = chain.cardano_cfg.byron_genesis_hash;
            block.vrf_nonce = chain.cardano_cfg.shelley_genesis_hash;
            file_remover remover;
            auto cr = std::make_shared<chunk_registry>(dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg, .fr=remover });
            const auto append = [&](const uint64_t slot) {
                block.slot = slot;
                cr->accept_anything_or_throw(cr->tip(), progress_point { slot }, [&] {
                    cr->add_buffer(cr->num_bytes(), block.cbor());
                });
                block.prev_hash = cr->tip()->hash;
                ++block.height;
            };
            const auto span = cr->config().byron_epoch_length;
            for (const auto slot: { uint64_t { 0 }, uint64_t { 2 }, span })
                append(slot);
            const auto path = cr->full_path(cr->chunks().begin()->second.rel_path());
            std::filesystem::rename(path, path + ".missing");
            expect_equal(cr->repack(chunk_registry::repack_mode_t::merge_closed, 2).chunks_repacked, 0);
            expect(throws([&] { cr->repack(chunk_registry::repack_mode_t::merge_closed, 1); }));
            expect_equal(cr->chunks().size(), 3);
            expect_equal(cr->save_state().partial_groups_merged, 0);
            expect_equal(cr->validator().snapshots().rbegin()->end_offset, cr->num_bytes());
            expect_equal(cr->chunks().size(), 3);
            std::filesystem::rename(path + ".missing", path);

            append(2 * span);
            append(2 * span + 2);
            {
                cardano::network::chain_source source { cr };
                auto old = source.current();
                expect_equal(cr->save_state().partial_groups_merged, 1);
                source.publish(cr->tip());
                const auto current = source.current();
                expect_equal(current->tip, old->tip);
                expect_equal(current->chunks.size(), 4);
                expect_equal(current->chunks.front()->info.num_blocks, 2);
                expect_equal(current->chunks.at(1)->info.data_hash, old->chunks.at(2)->info.data_hash);
                expect_equal(current->chunks.at(1)->info.compression_level, 9);
                expect_equal(current->chunks.at(2)->info.data_hash, old->chunks.at(3)->info.data_hash);
                expect_equal(current->chunks.at(3)->info.data_hash, old->chunks.at(4)->info.data_hash);
                uint8_vector expected;
                expected << *source.read_chunk(*old->chunks.at(0));
                expected << *source.read_chunk(*old->chunks.at(1));
                expect_equal(*source.read_chunk(*current->chunks.front()), expected);
                expect(std::filesystem::exists(path));
                old.reset();
                remover.remove();
                expect(!std::filesystem::exists(path));
                expect_equal(cr->save_state().partial_groups_merged, 0);
                expect_equal(cr->repack(chunk_registry::repack_mode_t::merge_closed).chunks_repacked, 0);
            }

            const auto expected_tip = cr->tip();
            const auto expected_size = cr->num_bytes();
            cr.reset();
            chunk_registry reloaded { dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg, .fr=remover } };
            expect_equal(reloaded.tip(), expected_tip);
            expect_equal(reloaded.chunks().size(), 4);
            expect_equal(reloaded.valid_end_offset(), expected_size);
            reloaded.truncate(reloaded.chunks().begin()->second.blocks.front().point());
            expect_equal(reloaded.num_blocks(), 1);
        };
        "state-save repack commits resume after publication failure"_test = [] {
            const auto chain = gen_chain({ .height=1 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            for (const bool automatic: { false, true }) {
                const file::tmp_directory dir { "validator-save-pending" };
                const std::filesystem::path root { dir.path() };
                const auto state = root / "compressed/state.bin";
                const auto saved = root / "saved-state.bin";
                file_remover remover;
                const chunk_registry_settings_t settings { .continuous=true, .ccfg=chain.cardano_cfg, .fr=remover };
                auto cr = std::make_unique<chunk_registry>(dir.path(), settings);
                block_producer block { crypto::ed25519::create_sk_from_seed(seed), seed, vrf03_create_sk_from_seed(seed) };
                block.prev_hash = chain.cardano_cfg.byron_genesis_hash;
                block.vrf_nonce = chain.cardano_cfg.shelley_genesis_hash;
                const auto append = [&](const uint64_t slot, const bool final_snapshot=false) {
                    block.slot = slot;
                    progress_point target { slot };
                    target.final_snapshot = final_snapshot;
                    cr->accept_anything_or_throw(cr->tip(), target, [&] {
                        cr->add_buffer(cr->num_bytes(), block.cbor());
                    });
                    block.prev_hash = cr->tip()->hash;
                    ++block.height;
                };
                const auto span = cr->config().byron_epoch_length;
                for (const auto slot: { uint64_t { 0 }, uint64_t { 2 }, span })
                    append(slot);
                const auto obstruct = [&] {
                    std::filesystem::rename(state, saved);
                    std::filesystem::create_directory(state);
                };
                if (automatic) {
                    // Let the chain commit succeed, then fail the repack commit
                    // performed by its automatic final save.
                    const chunk_processor processor { .commit_tx=obstruct };
                    cr->register_processor(processor);
                    expect(throws([&] { append(2 * span, true); }));
                    cr->remove_processor(processor);
                } else {
                    obstruct();
                    expect(throws([&] { cr->save_state(); }));
                }
                const auto expected_tip = cr->tip();
                const auto expected_chunks = cr->num_blocks() - 1;
                size_t pending = 0;
                for (const auto &entry: std::filesystem::directory_iterator(root / "transactions"))
                    pending += entry.path().filename().string().starts_with("pending-");
                expect_equal(pending, 1);
                expect(throws([&] { cr->maintenance(); }));
                expect(throws([&] { cr->truncate(expected_tip); }));
                cr.reset();
                std::filesystem::remove(state);
                std::filesystem::rename(saved, state);

                chunk_registry recovered { dir.path(), settings };
                expect_equal(recovered.tip(), expected_tip);
                expect_equal(recovered.chunks().size(), expected_chunks);
                expect_equal(recovered.valid_end_offset(), recovered.num_bytes());
                expect(std::filesystem::is_empty(root / "transactions"));
                recovered.truncate(expected_tip);
                expect_equal(recovered.tip(), expected_tip);
            }
        };
        "rollback"_test = [&] {
            std::filesystem::remove_all(data_dir);
            const std::string chunk1_name { "chunk1.chunk" };
            const auto chunk1_path = fmt::format("{}/{}", data_dir, chunk1_name);
            const auto chain1 = gen_chain();
            zstd::write(chunk1_path, chain1.data);
            chunk_registry cr { data_dir, chunk_registry_settings_t { .ccfg=cardano::config { chain1.cfg } } };
            expect(cr.valid_end_offset() == 0ULL);
            const auto ex_ptr = cr.accept_progress({}, *chain1.tip, [&] {
                throw error("some failure, rollback now");
                cr.add_file(0, chunk1_path);
            });
            expect(static_cast<bool>(ex_ptr));
            expect(cr.valid_end_offset() == 0ULL);
        };
        "progress_despite_failure"_test = [&] {
            std::filesystem::remove_all(data_dir);
            const std::string chunk1_name { "chunk1.chunk" };
            const auto chunk1_path = fmt::format("{}/{}", data_dir, chunk1_name);
            const auto chain1 = gen_chain();
            zstd::write(chunk1_path, chain1.data);
            chunk_registry cr { data_dir, chunk_registry_settings_t { .ccfg=cardano::config { chain1.cfg } } };
            expect(cr.valid_end_offset() == 0ULL);
            const auto ex_ptr = cr.accept_progress({}, *chain1.tip, [&] {
                cr.add_file(0, chunk1_path);
                throw error("some failure, rollback now");
            });
            expect(static_cast<bool>(ex_ptr));
            expect(cr.valid_end_offset() == chain1.data.size()) << cr.valid_end_offset();
        };
        "failure at block 7"_test = [&] {
            static constexpr uint64_t failure_height = 7;
            std::filesystem::remove_all(data_dir);
            const std::string chunk1_name { "chunk1.chunk" };
            const auto chunk1_path = fmt::format("{}/{}", data_dir, chunk1_name);
            const auto chain1 = gen_chain({ .failure_height=failure_height });
            zstd::write(chunk1_path, chain1.data);
            chunk_registry cr { data_dir, chunk_registry_settings_t { .ccfg=cardano::config { chain1.cfg } } };
            expect(cr.valid_end_offset() == 0ULL);
            const auto ex_ptr = cr.accept_progress({}, *chain1.tip, [&] {
                cr.add_file(0, chunk1_path);
            });
            expect(static_cast<bool>(ex_ptr));
            expect(cr.num_blocks() == failure_height) << cr.num_blocks();
            size_t expected_size = 0;
            for (size_t i = 0; i < failure_height; ++i)
                expected_size += chain1.blocks.at(i)->blk.raw().size();
            const auto expected_data = static_cast<buffer>(chain1.data).subbuf(0, expected_size);
            expect_equal(expected_size, cr.valid_end_offset());
            expect(cr.valid_end_offset() < chain1.data.size()) << cr.valid_end_offset();
            expect(!cr.chunks().empty());
            if (!cr.chunks().empty()) {
                const auto &stored_chunk = cr.chunks().begin()->second;
                expect_equal(expected_size, stored_chunk.data_size);
                expect_equal(crypto::blake2b::digest<cardano::block_hash>(expected_data), stored_chunk.data_hash);
                expect(zstd::read(cr.full_path(stored_chunk.rel_path())) == expected_data);
            }
        };
        "snapshot certified core reload"_test = [] {
            const std::string dir { "tmp/validator-snapshot-core" };
            const auto chunk_path = fmt::format("{}/chain.chunk", dir);
            std::filesystem::remove_all(dir);
            const auto chain = gen_chain();
            zstd::write(chunk_path, chain.data);
            uint64_t core_offset = 0;
            {
                chunk_registry cr { dir, chunk_registry_settings_t { .ccfg=cardano::config { chain.cfg } } };
                expect(!cr.accept_progress({}, *chain.tip, [&] { cr.add_file(0, chunk_path); }));
                core_offset = cr.chunks().begin()->second.blocks.front().end_offset();
                expect(cr.validator().snapshots().empty());
                cr.save_state();
            }
            const auto snapshot_state_path = dir + "/validate/state.json";
            auto snapshots = json::load(snapshot_state_path);
            expect(fatal(snapshots.as_array().size() == 1));
            auto &latest = snapshots.as_array().back().as_object();
            latest.insert_or_assign("trustedAuthorityEpoch", json::value(nullptr));
            latest.insert_or_assign("certifiedCoreOffset", core_offset);
            json::save_pretty(snapshot_state_path, snapshots);

            chunk_registry restored { dir, chunk_registry_settings_t { .ccfg=cardano::config { chain.cfg } } };
            expect_equal(chain.data.size(), restored.valid_end_offset());
            const auto core = restored.core_tip();
            expect(core && core->end_offset == core_offset);
        };
        "VRF-disabled validation has no certified core"_test = [] {
            const std::string dir { "tmp/validator-no-vrf-core" };
            const auto chunk_path = fmt::format("{}/chain.chunk", dir);
            std::filesystem::remove_all(dir);
            const auto chain = gen_chain();
            zstd::write(chunk_path, chain.data);
            chunk_registry cr { dir, chunk_registry_settings_t { .validate_vrf=false, .ccfg=cardano::config { chain.cfg } } };
            expect(!cr.accept_progress({}, *chain.tip, [&] { cr.add_file(0, chunk_path); }));
            expect(!cr.core_tip());
        };
        "snapshot cadence follows the security window"_test = [] {
            using policy = validator::snapshot_policy;
            using namespace std::chrono_literals;
            expect(!policy::due(100, 103, 90, 2, 9min));
            expect(policy::due(100, 103, 90, 2, 10min));
            expect(policy::due(100, 102, 97, 2, 0s));
            expect(!policy::due(100, 102, 98, 2, 20min));
            expect(!policy::due(100, 100, 100, 2, 20min));
            expect(policy::due(100, {}, 97, 2, 0s));
            expect(!policy::due(2, {}, {}, 2, 20min));
            expect(policy::due(3, {}, {}, 2, 0s));
            expect(!policy::due(100, 102, 97, 2, 9min, true));
            expect(policy::due(100, 102, 97, 2, 10min, true));
            expect(!policy::due(102, 102, 97, 2, 20min, true));
            expect(policy::due(100, 103, 90, 2, 10min, true));
        };
        "two forward snapshots preserve a rollback anchor"_test = [] {
            const auto initial = gen_chain({ .height=0 });
            auto genesis = initial.cfg.at("shelley-genesis").json();
            genesis["securityParam"] = 2;
            mock_chain_config settings { .height=0 };
            settings.cfg.emplace("shelley-genesis", std::move(genesis));
            const auto chain = gen_chain(settings);
            const auto &cfg = chain.cardano_cfg;
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            for (const bool continuous: { false, true }) {
                const file::tmp_directory dir { continuous ? "validator-two-live" : "validator-two-batch" };
                file_remover remover;
                const chunk_registry_settings_t registry_settings {
                    .validate_vrf=false, .continuous=continuous, .ccfg=cfg, .fr=remover, .validation=validator::validation_mode::none
                };
                std::vector<cardano::point> tips;
                {
                    chunk_registry cr { dir.path(), registry_settings };
                    block_producer block { crypto::ed25519::create_sk_from_seed(seed), seed, vrf03_create_sk_from_seed(seed) };
                    block.prev_hash = cfg.byron_genesis_hash;
                    block.vrf_nonce = cfg.shelley_genesis_hash;
                    for (size_t height = 0; height < 9; ++height) {
                        block.height = height;
                        block.slot = height * 2;
                        cr.accept_anything_or_throw(cr.tip(), progress_point { block.slot }, [&] {
                            cr.add_buffer(cr.num_bytes(), block.cbor());
                        });
                        tips.emplace_back(*cr.tip());
                        block.prev_hash = cr.tip()->hash;
                        if (height == 0)
                            cr.save_state();
                        const auto points = snapshot_points(cr);
                        expect(fatal(!points.empty()));
                        const auto latest = height / 3 * 3;
                        expect_equal(points.front(), tips.at(latest));
                        expect_equal(points.size(), latest ? 2 : 1);
                        if (latest)
                            expect_equal(points.back(), tips.at(latest - 3));
                    }
                    cr.save_state();
                    const auto points = snapshot_points(cr);
                    expect(fatal(points.size() == 2));
                    expect_equal(points.front(), tips.at(8));
                    expect_equal(points.back(), tips.at(3));
                    cr.save_state();
                    expect_equal(snapshot_points(cr), points);
                    size_t files = 0;
                    for (const auto &entry: std::filesystem::directory_iterator(dir.path() + "/validate"))
                        if (entry.path().filename().string().starts_with("ledger-") && entry.path().extension() == ".bin")
                            ++files;
                    expect_equal(files, 2);
                    cr.truncate(tips.at(7));
                    expect_equal(cr.tip(), cardano::optional_point { tips.at(7) });
                    expect_equal(cr.validator().state().end_offset(), tips.at(7).end_offset);
                }
                chunk_registry restored { dir.path(), registry_settings };
                expect_equal(restored.tip(), cardano::optional_point { tips.at(7) });
                restored.save_state();
                const auto points = snapshot_points(restored);
                expect(fatal(points.size() == 2));
                expect_equal(points.front(), tips.at(7));
                expect_equal(points.back(), tips.at(3));
                for (const auto &point: points) {
                    cardano::ledger::state saved { cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                    restored.validator().load_snapshot(saved, *restored.validator().snapshots().at_offset(point.end_offset));
                    expect_equal(saved.end_offset(), point.end_offset);
                    expect_equal(saved.valid_end_offset(), point.end_offset);
                }
            }
        };
        "catch-up captures an anchor before the security window"_test = [] {
            const auto initial = gen_chain({ .height=0 });
            auto genesis = initial.cfg.at("shelley-genesis").json();
            genesis["securityParam"] = 2;
            mock_chain_config settings { .height=9 };
            settings.cfg.emplace("shelley-genesis", std::move(genesis));
            const auto chain = gen_chain(settings);
            const file::tmp_directory dir { "validator-window-entry" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .validate_vrf=false, .ccfg=chain.cardano_cfg } };
            progress_point target { *chain.tip };
            target.final_snapshot = true;
            cr.before_commit([&] {
                const auto points = snapshot_points(cr);
                expect(fatal(points.size() == 1));
                expect_equal(points.front().height, chain.tip->height - cr.config().shelley_security_param - 1);
            });
            cr.accept_anything_or_throw({}, target, [&] {
                size_t offset = 0;
                for (const auto &block: chain.blocks) {
                    const auto bytes = block->blk.raw();
                    cr.add_buffer(offset, uint8_vector { bytes });
                    offset += bytes.size();
                }
            });
            cr.before_commit({});
            const auto points = snapshot_points(cr);
            expect(fatal(points.size() == 2));
            expect_equal(points.front(), *cr.tip());
            expect_equal(points.back().height, cr.tip()->height - cr.config().shelley_security_param - 1);
            std::map<std::filesystem::path, std::filesystem::file_time_type> snapshots;
            for (const auto &entry: std::filesystem::directory_iterator(dir.path() + "/validate"))
                if (entry.path().extension() == ".bin")
                    snapshots.emplace(entry.path(), entry.last_write_time());
            expect_equal(snapshots.size(), 2);
            cr.save_state();
            for (const auto &[path, modified]: snapshots)
                expect(std::filesystem::exists(path) && std::filesystem::last_write_time(path) == modified);
        };
        "revalidation commits recoverable prefixes without losing unread chunks"_test = [] {
            const auto chain = gen_chain({ .height=0 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            for (const size_t interrupt_at: { 0, 1, 2 }) {
                const file::tmp_directory dir { "validator-revalidate-prefix" };
                file_remover remover;
                const chunk_registry_settings_t settings { .validate_vrf=false, .ccfg=chain.cardano_cfg, .fr=remover };
                std::vector<std::string> source_paths;
                cardano::optional_point target;
                const auto source = dir.path() + "/compressed/revalidate-source.bin";
                {
                    chunk_registry cr { dir.path(), settings };
                    cr.validation(validator::validation_mode::none);
                    block_producer block { crypto::ed25519::create_sk_from_seed(seed), seed, vrf03_create_sk_from_seed(seed) };
                    block.prev_hash = chain.cardano_cfg.byron_genesis_hash;
                    block.vrf_nonce = chain.cardano_cfg.shelley_genesis_hash;
                    cr.accept_anything_or_throw({}, progress_point { 3 * chain.cardano_cfg.shelley_epoch_length }, [&] {
                        for (size_t height = 0; height < 6; ++height) {
                            block.height = height;
                            block.slot = height / 2 * chain.cardano_cfg.shelley_epoch_length + height % 2 * 2;
                            auto bytes = block.cbor();
                            const parsed_block parsed { bytes, chain.cardano_cfg };
                            block.prev_hash = parsed.blk->hash();
                            cr.add_buffer(cr.num_bytes(), std::move(bytes));
                        }
                    });
                    expect(fatal(cr.chunks().size() == 6));
                    for (const auto &[offset, chunk]: cr.chunks()) {
                        source_paths.emplace_back(cr.full_path(chunk.rel_path()));
                    }
                    target = cr.tip();
                    const auto first_epoch_tip = cr.find_block_by_slot(2).point();
                    size_t commits = 0;
                    cr.before_commit([&] {
                        if (++commits == interrupt_at) [[unlikely]] {
                            throw error("injected revalidation interruption");
                        }
                    });
                    const auto revalidate = [&] { cr.revalidate(target, std::chrono::seconds { 0 }); };
                    if (interrupt_at) {
                        expect(throws(revalidate));
                        expect_equal(commits, interrupt_at);
                        expect_equal(cr.tip(), interrupt_at == 2 ? cardano::optional_point { first_epoch_tip } : target);
                        expect(std::filesystem::exists(source));
                    } else {
                        revalidate();
                        expect_equal(commits, 3);
                        expect_equal(cr.tip(), target);
                        expect_equal(snapshot_points(cr).size(), 2);
                        expect(!std::filesystem::exists(source));
                    }
                    cr.before_commit({});
                }
                if (interrupt_at) {
                    remover.remove();
                    for (const auto &path: source_paths) {
                        expect(std::filesystem::exists(path));
                    }
                    chunk_registry recovered { dir.path(), settings };
                    expect_equal(recovered.tip(), target);
                    expect_equal(recovered.validator().state().end_offset(), target->end_offset);
                    expect(fatal(!recovered.indexer().slices().empty()));
                    expect_equal(recovered.indexer().slices().back().end_offset(), target->end_offset);
                    expect(!std::filesystem::exists(source));
                }
            }
        };
        "replay rediscovers Shelley before closing a fragmented epoch"_test = [] {
            const auto chain = gen_chain({ .height=0 });
            const auto &cfg = chain.cardano_cfg;
            expect(!cfg.shelley_start_known());
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            for (const auto mode: { validator::validation_mode::full, validator::validation_mode::turbo }) {
                const file::tmp_directory dir { "validator-replay-shelley-boundary" };
                file_remover remover;
                const chunk_registry_settings_t settings {
                    .validate_vrf=false, .continuous=true, .ccfg=cfg, .fr=remover, .validation=mode
                };
                cardano::optional_point target;
                {
                    chunk_registry cr { dir.path(), settings };
                    block_producer block { crypto::ed25519::create_sk_from_seed(seed), seed, vrf03_create_sk_from_seed(seed) };
                    block.prev_hash = cfg.byron_genesis_hash;
                    block.vrf_nonce = cfg.shelley_genesis_hash;
                    cr.accept_anything_or_throw({}, progress_point { cfg.shelley_epoch_length + 2 }, [&] {
                        for (const uint64_t slot: { uint64_t { 0 }, cfg.byron_epoch_length + 2, cfg.shelley_epoch_length + 2 }) {
                            block.slot = slot;
                            auto bytes = block.cbor();
                            const parsed_block parsed { bytes, cfg };
                            block.prev_hash = parsed.blk->hash();
                            cr.add_buffer(cr.num_bytes(), std::move(bytes));
                            ++block.height;
                        }
                    });
                    expect_equal(cr.chunks().size(), 3);
                    target = cr.tip();
                    const auto first_epoch_tip = cr.find_block_by_slot(cfg.byron_epoch_length + 2).point();
                    size_t commits = 0;
                    cr.before_commit([&] {
                        expect_equal(cr.tip(), ++commits == 1 ? cardano::optional_point { first_epoch_tip } : target);
                    });
                    cr.revalidate(target, std::chrono::seconds { 0 });
                    cr.before_commit({});
                    expect_equal(commits, 2);
                    expect_equal(cr.tip(), target);
                }
                json::save_pretty(dir.path() + "/validate/state.json", json::array {});
                chunk_registry recovered { dir.path(), settings };
                expect_equal(recovered.tip(), target);
                expect_equal(recovered.validator().state().end_offset(), target->end_offset);
                expect_equal(recovered.valid_end_offset(), recovered.num_bytes());
                expect(fatal(!recovered.indexer().slices().empty()));
                expect_equal(recovered.indexer().slices().back().end_offset(), target->end_offset);
            }
        };
        "revalidation selects a registered chunk boundary or genesis"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            const file::tmp_directory dir { "validator-revalidate-target" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .ccfg=chain.cardano_cfg } };
            const auto split = chain.data.size() - chain.blocks.back()->blk.raw().size();
            cr.accept_anything_or_throw({}, *chain.tip, [&] {
                cr.add_buffer(0, uint8_vector { static_cast<buffer>(chain.data).subbuf(0, split) });
                cr.add_buffer(split, uint8_vector { chain.blocks.back()->blk.raw() });
            });
            const auto interior = cr.chunks().begin()->second.blocks.front().point();
            const auto prefix = cr.chunks().begin()->second.blocks.back().point();
            expect(throws([&] { cr.revalidate(interior); }));
            expect_equal(cr.tip(), chain.tip);
            cr.revalidate(prefix);
            expect_equal(cr.tip(), cardano::optional_point { prefix });
            cr.revalidate({});
            expect(cr.empty());
            expect_equal(cr.valid_end_offset(), 0);
        };
        "a final snapshot does not manufacture historical states"_test = [] {
            const auto initial = gen_chain({ .height=0 });
            auto genesis = initial.cfg.at("shelley-genesis").json();
            genesis["securityParam"] = 2;
            mock_chain_config settings { .height=6 };
            settings.cfg.emplace("shelley-genesis", std::move(genesis));
            const auto chain = gen_chain(settings);
            const file::tmp_directory dir { "validator-forward-only" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .validate_vrf=false, .ccfg=chain.cardano_cfg } };
            progress_point target { *chain.tip };
            target.height = 100;
            cr.accept_anything_or_throw({}, target, [&] { cr.add_buffer(0, uint8_vector { chain.data }); });
            expect(cr.validator().snapshots().empty());
            const auto tip = cr.tip();
            cr.save_state();
            expect_equal(cr.validator().snapshots().size(), 1);
            expect_equal(snapshot_points(cr).front(), *tip);
            expect_equal(cr.tip(), tip);
            const auto first = cr.chunks().begin()->second.blocks.front().point();
            cr.truncate(first);
            expect_equal(cr.tip(), cardano::optional_point { first });
            expect_equal(cr.validator().state().end_offset(), first.end_offset);
        };
        "startup reconciles snapshots and indexes"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            scheduler sched { 4 };
            const auto baseline_dir = storage::test_directory("validator-recovery-baseline");
            cardano::ledger::state expected_ledger { chain.cardano_cfg, sched, cardano::ledger::state::init_mode::empty };
            {
                file_remover remover;
                chunk_registry baseline { baseline_dir.path() + "/reference", chunk_registry_settings_t {
                    .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched } };
                baseline.accept_anything_or_throw({}, *chain.tip, [&] { baseline.add_buffer(0, chain.data); });
                baseline.save_state();
                baseline.validator().load_snapshot(expected_ledger, *baseline.validator().snapshots().rbegin());
            }
            const auto transactions = [](const chunk_registry &cr) {
                std::vector<std::string> result;
                index::reader_multi<index::tx::item> reader { cr.indexer().reader_paths("tx") };
                index::tx::item item;
                while (reader.read(item))
                    result.emplace_back(fmt::format("{}:{}:{}:{}", item.hash,
                        static_cast<uint64_t>(item.offset), static_cast<uint64_t>(item.wit_rel_offset), static_cast<uint64_t>(item.invalid)));
                return result;
            };
            const auto prepare = [&](const std::string &path, const bool save_latest) {
                file_remover remover;
                chunk_registry cr { path, chunk_registry_settings_t { .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched } };
                const auto first = chain.blocks.front()->blk.raw();
                cr.accept_anything_or_throw({}, *chain.tip, [&] {
                    cr.add_buffer(0, uint8_vector { first });
                });
                cr.save_state();
                cr.accept_anything_or_throw(cr.tip(), *chain.tip, [&] {
                    cr.add_buffer(first.size(), uint8_vector { static_cast<buffer>(chain.data).subbuf(first.size()) });
                });
                if (save_latest)
                    cr.save_state();
                return std::pair { path, transactions(cr) };
            };
            const auto saved_baseline = prepare(baseline_dir.path() + "/saved", true);
            const auto ahead_baseline = prepare(baseline_dir.path() + "/ahead", false);
            for (const std::string_view damage: { "index ahead", "index behind", "missing index metadata",
                    "malformed index metadata", "invalid index entry", "missing ledger metadata",
                    "malformed ledger metadata", "invalid ledger entry", "missing latest snapshot",
                    "corrupt latest snapshot", "wrong snapshot branch", "legacy snapshot metadata" }) {
                const auto &[source, expected_transactions] = damage == "index ahead" ? ahead_baseline : saved_baseline;
                const auto dir = storage::test_directory("validator-independent-recovery");
                std::filesystem::copy(source, dir.path(), std::filesystem::copy_options::recursive);
                file_remover remover;
                const chunk_registry_settings_t settings { .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched };
                const auto index_path = dir.path() + "/index/state.json";
                const auto ledger_path = dir.path() + "/validate/state.json";
                auto index_state = json::load(index_path).as_array();
                auto ledger_state = json::load(ledger_path).as_array();
                if (damage == "index behind") {
                    index_state.pop_back();
                    json::save_pretty(index_path, index_state);
                } else if (damage == "missing index metadata") {
                    std::filesystem::remove(index_path);
                } else if (damage == "malformed index metadata") {
                    file::write(index_path, std::string_view { "{" });
                } else if (damage == "invalid index entry") {
                    index_state.back() = json::object {};
                    json::save_pretty(index_path, index_state);
                } else if (damage == "missing ledger metadata") {
                    std::filesystem::remove(ledger_path);
                } else if (damage == "malformed ledger metadata") {
                    file::write(ledger_path, std::string_view { "[" });
                } else if (damage == "invalid ledger entry") {
                    ledger_state.back() = json::object {};
                    json::save_pretty(ledger_path, ledger_state);
                } else if (damage == "missing latest snapshot" || damage == "corrupt latest snapshot") {
                    const auto offset = json::value_to<uint64_t>(ledger_state.back().at("endOffset"));
                    const auto path = dir.path() + fmt::format("/validate/ledger-{:013}.bin", offset);
                    if (damage == "missing latest snapshot")
                        std::filesystem::remove(path);
                    else
                        std::filesystem::resize_file(path, 0);
                } else if (damage == "wrong snapshot branch") {
                    ledger_state.back().as_object()["blockHash"] = fmt::format("{}", cardano::block_hash {});
                    json::save_pretty(ledger_path, ledger_state);
                } else if (damage == "legacy snapshot metadata") {
                    for (auto &snap: ledger_state)
                        snap.as_object().erase("blockHash");
                    json::save_pretty(ledger_path, ledger_state);
                }
                {
                    chunk_registry recovered { dir.path(), settings };
                    expect_equal(recovered.tip(), chain.tip, damage);
                    expect_equal(recovered.valid_end_offset(), chain.data.size(), damage);
                    // gen_chain emits Babbage blocks without protocol upgrades. Snapshot loading
                    // selects the era-specific state class, so compare two loaded snapshots.
                    cardano::ledger::state saved { chain.cardano_cfg, sched, cardano::ledger::state::init_mode::empty };
                    expect(fatal(!recovered.validator().snapshots().empty()));
                    recovered.validator().load_snapshot(saved, *recovered.validator().snapshots().rbegin());
                    expect(saved == expected_ledger) << damage;
                    expect(transactions(recovered) == expected_transactions) << damage;
                    if (damage == "wrong snapshot branch") {
                        const auto &latest = *recovered.validator().snapshots().rbegin();
                        expect(latest.block_hash == std::optional<cardano::block_hash> { chain.tip->hash });
                    }
                }
                chunk_registry reopened { dir.path(), settings };
                expect_equal(reopened.tip(), chain.tip, damage);
                expect(reopened.validator().state() == expected_ledger) << damage;
                expect(transactions(reopened) == expected_transactions) << damage;
            }
        };
        "failed snapshot metadata publication preserves the previous snapshots"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            const file::tmp_directory dir { "validator-snapshot-publication" };
            file_remover remover;
            const chunk_registry_settings_t settings { .ccfg=chain.cardano_cfg, .fr=remover };
            {
                chunk_registry cr { dir.path(), settings };
                for (size_t i = 0; i < chain.blocks.size(); ++i) {
                    cr.accept_anything_or_throw(cr.tip(), *chain.tip, [&] {
                        cr.add_buffer(cr.num_bytes(), uint8_vector { chain.blocks.at(i)->blk.raw() });
                    });
                    if (i < 2)
                        cr.save_state();
                }
                const auto previous = cr.validator().snapshots();
                expect_equal(previous.size(), 2);
                const auto metadata = dir.path() + "/validate/state.json";
                const auto original = file::read(metadata);
                // The snapshot binary can publish, but its metadata write must fail.
                std::filesystem::create_directory(metadata + ".tmp");
                expect(throws([&] { cr.save_state(); }));
                expect(cr.validator().snapshots() == previous);
                expect(file::read(metadata) == original);
                remover.remove();
                for (const auto &snap: previous) {
                    cardano::ledger::state saved { chain.cardano_cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                    cr.validator().load_snapshot(saved, snap);
                    expect_equal(saved.end_offset(), snap.end_offset);
                }
                std::filesystem::remove(metadata + ".tmp");
                cr.save_state();
                expect_equal(cr.validator().snapshots().rbegin()->end_offset, cr.num_bytes());
            }
            chunk_registry reopened { dir.path(), settings };
            expect_equal(reopened.tip(), chain.tip);
            expect_equal(reopened.valid_end_offset(), chain.data.size());
        };
        "export selects the newest immutable supported snapshot"_test = [] {
            const auto make_snapshot = [](const uint64_t epoch, const uint64_t offset) {
                return validator::snapshot { epoch, offset, epoch * 100, true };
            };
            auto oldest = make_snapshot(8, 100);
            const auto rollback = make_snapshot(9, 200);
            const auto newest = make_snapshot(10, 300);
            const cardano::optional_point immutable_tip { cardano::point { {}, 1000, 100, 300 } };
            validator::snapshot_set snapshots;
            expect(!snapshots.best_exportable(immutable_tip));
            for (const auto &snap: { oldest, rollback, newest })
                snapshots.emplace(validator::snapshot::from_json(snap.to_json()));
            expect(snapshots.best_exportable(immutable_tip) == snapshots.at_offset(newest.end_offset));
            expect(snapshots.best_exportable(immutable_tip, true) == snapshots.at_offset(newest.end_offset));
            auto wrong_slot = immutable_tip;
            ++wrong_slot->slot;
            expect(!snapshots.best_exportable(wrong_slot, true));
            expect(!snapshots.best_exportable({}));
            auto before_export = immutable_tip;
            before_export->end_offset = oldest.end_offset - 1;
            expect(!snapshots.best_exportable(before_export));
            before_export->end_offset = oldest.end_offset;
            expect(snapshots.best_exportable(before_export) == snapshots.at_offset(oldest.end_offset));
            before_export->slot = oldest.last_slot;
            // Later saved states must not hide an exact historical export.
            expect(snapshots.best_exportable(before_export, true) == snapshots.at_offset(oldest.end_offset));
            auto wrong_offset = before_export;
            ++wrong_offset->end_offset;
            expect(!snapshots.best_exportable(wrong_offset, true));

            snapshots.erase(newest);
            expect(snapshots.best_exportable(immutable_tip) == snapshots.at_offset(rollback.end_offset));
            expect(!snapshots.best_exportable(immutable_tip, true));
            snapshots.erase(oldest);
            oldest.exportable = false;
            snapshots.emplace(oldest);
            expect(snapshots.best_exportable(immutable_tip) == snapshots.at_offset(rollback.end_offset));
            snapshots.erase(rollback);
            expect(!snapshots.best_exportable(immutable_tip));

            snapshots.clear();
            for (const auto &snap: { make_snapshot(8, 100),
                    make_snapshot(9, 200) })
                snapshots.emplace(snap);
            expect(snapshots.best_exportable(immutable_tip) == snapshots.at_offset(200));
            expect(snapshots.best_exportable(before_export) == snapshots.at_offset(100));
        };
        "snapshot provenance"_test = [] {
            const validator::snapshot original {
                7, 1234, 567, true, std::optional<uint64_t> { 6 }, 1000,
                validator::snapshot_format_version
            };
            expect_equal(original, validator::snapshot::from_json(original.to_json()));
            auto fully_validated = original;
            fully_validated.full_validation = true;
            expect_equal(fully_validated, validator::snapshot::from_json(fully_validated.to_json()));
            auto unclassified = fully_validated.to_json();
            unclassified.erase("fullValidation");
            expect(!validator::snapshot::from_json(unclassified).full_validation);
            const validator::snapshot without_core {
                7, 1234, 567, true, std::nullopt, 0, validator::snapshot_format_version
            };
            expect_equal(without_core, validator::snapshot::from_json(without_core.to_json()));
            auto legacy = original.to_json();
            legacy["role"] = "epoch-end";
            expect_equal(original, validator::snapshot::from_json(legacy));
            auto identified = original;
            identified.block_hash = cardano::block_hash::from_hex(
                "1111111111111111111111111111111111111111111111111111111111111111");
            expect_equal(identified, validator::snapshot::from_json(identified.to_json()));
            auto without_hash = identified.to_json();
            without_hash.erase("blockHash");
            expect_equal(original, validator::snapshot::from_json(without_hash));
            validator::snapshot zero { 0, 0, 0, false };
            zero.block_hash = *identified.block_hash;
            expect(!zero.matches({}));
        };
    };
};
