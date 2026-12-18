/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/network/chain-source.hpp>
#include <turbo/chunk-registry.hpp>
#include <turbo/common/test.hpp>
#include <turbo/storage/test.hpp>
#include <turbo/sync/mocks.hpp>
#include <turbo/validator-undo.hpp>
#include <array>
#include <atomic>
#include <future>
#include <latch>
#include <stdexcept>
#include <system_error>
#include <thread>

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
        "deferred VRF and witness checks follow preparation in chain order"_test = [] {
            scheduler sched{ 1 };
            std::string order;
            sched.submit("signature", validator::validation_priority(100), [&] { order += 's'; });
            sched.submit("vrf", validator::validation_priority(50), [&] { order += 'v'; });
            sched.submit("plutus", validator::validation_priority(10), [&] { order += 'p'; });
            sched.submit("prepare", 200, [&] { order += 'b'; });
            sched.process(false);
            expect_equal(order, std::string{ "bpvs" });
            static_assert(validator::validation_priority(0) < 0);
            static_assert(validator::validation_priority(UINT64_MAX) == INT64_MIN);
        };
        "validation publishes only after sealing and the last successful check"_test = [] {
            scheduler sched{ 1 };
            validator::validation_run run{ sched };
            validator::validation_group segment{ run }, witnesses{ run }, leaders{ run }, batch{ run };
            size_t published = 0;
            auto vrf = leaders.add_check();
            batch.submit(0, "witness", 1, [] {});
            batch.seal(witnesses.add_check());
            witnesses.seal(segment.add_check());
            leaders.seal(segment.add_check());
            segment.seal([&] { ++published; });
            vrf();
            expect_equal(published, 0U);
            sched.process(false);
            expect_equal(published, 1U);

            validator::validation_group early{ run };
            early.submit(1, "witness", 1, [] {});
            sched.process(false);
            expect_equal(published, 1U);
            early.seal([&] { ++published; });
            expect_equal(published, 2U);
        };
        "delayed failures prevent publication and preserve the earliest error"_test = [] {
            scheduler sched{ 1 };
            validator::validation_run run{ sched };
            validator::validation_group earlier{ run }, later{ run };
            bool published = false;
            earlier.submit(10, "witness", 2, [] { throw std::logic_error{ "earlier" }; });
            later.submit(20, "witness", 3, [] { throw std::runtime_error{ "later" }; });
            later.submit(30, "witness", 1, [&] { published = true; });
            earlier.seal([&] { published = true; });
            later.seal([&] { published = true; });
            expect(!sched.process_ok(false));
            expect(!published);
            expect_equal(run.limit(), 10U);
            expect(throws<std::logic_error>([&] { run.check(10); }));
        };
        "validation cancels only this run beyond its earliest failure"_test = [] {
            scheduler sched{ 1 };
            validator::validation_run run{ sched }, other{ sched };
            size_t completed = 0;
            auto token = std::make_shared<int>();
            run.submit(10, "earlier", 1, [&] { ++completed; });
            run.submit(20, "failed", 1, [&, token] { completed += 10; });
            run.submit(30, "later", 1, [&, token] { completed += 10; });
            other.submit(30, "later", 1, [&] { ++completed; });
            const auto first = std::make_exception_ptr(std::logic_error{ "first" });
            const auto earlier = std::make_exception_ptr(std::logic_error{ "earlier" });
            run.fail(30, first);
            run.fail(20, earlier);
            run.fail(40, first);
            run.submit(21, "late submission", 1, [&, token] { completed += 10; });
            expect_equal(token.use_count(), 1);
            expect(run.failure() == earlier);
            expect(throws<std::logic_error>([&] { run.check(20); }));
            sched.process(false);
            expect_equal(completed, 2U);
            run.reset();
            expect(!run.failed());
            run.check(30);
        };
        "validation cancels queued partitions and drains earlier work during submission"_test = [] {
            scheduler sched{ 4 };
            validator::validation_run run{ sched }, other{ sched };
            const auto failure = std::make_exception_ptr(std::logic_error{ "invalid witness" });
            std::latch busy{ 4 }, release{ 1 };
            std::atomic_size_t completed = 0;
            auto token = std::make_shared<int>();
            expect(throws<scheduler_error>([&] {
                sched.wait_all("part", [&](const auto &, const auto &submit) {
                    for (size_t i = 0; i < 4; ++i)
                        run.submit_part(submit, 10, "part", 1, [&] {
                            busy.count_down();
                            release.wait();
                            ++completed;
                        });
                    busy.wait();
                    run.submit_part(submit, 20, "part", 1, [&, token] { completed += 100; });
                    run.submit_part(submit, 30, "part", 1, [&, token] { completed += 100; });
                    other.submit_part(submit, 30, "part", 1, [&] { ++completed; });
                    run.fail(20, failure);
                    run.submit_part(submit, 20, "part", 1, [&, token] { completed += 100; });
                    run.submit_part(submit, 15, "part", 1, [&] { ++completed; });
                    const auto refs = token.use_count();
                    release.count_down();
                    expect_equal(refs, 1);
                });
            }));
            expect_equal(completed.load(), 6U);
            expect(run.failure() == failure);
            expect(sched.process_ok(false));
        };
        "a failing partition cancels later siblings and preserves its exception"_test = [] {
            scheduler sched{ 4 };
            validator::validation_run run{ sched };
            std::latch busy{ 3 }, release{ 1 }, submitted{ 1 };
            for (size_t i = 0; i < 3; ++i)
                sched.submit("busy", 1, [&] { busy.count_down(); release.wait(); });
            busy.wait();
            size_t completed = 0;
            expect(throws<scheduler_error>([&] {
                sched.wait_all("part", [&](const auto &, const auto &submit) {
                    run.submit_part(submit, 20, "part", 2, [&] {
                        submitted.wait();
                        throw std::logic_error{ "invalid partition" };
                    });
                    run.submit_part(submit, 30, "part", 1, [&] { completed += 100; });
                    run.submit_part(submit, 10, "part", 1, [&] { ++completed; });
                    submitted.count_down();
                });
            }));
            release.count_down();
            expect_equal(completed, 1U);
            expect_equal(run.limit(), 20U);
            expect(throws<std::logic_error>([&] { run.check(20); }));
            expect(!sched.process_ok(false));
        };
        "native undo round-trips through checkpoint frames"_test = [] {
            using namespace cardano::ledger;
            const auto &cfg = cardano::config::get();
            cardano::ledger::state ledger{ cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
            const cardano::tx_out_ref id{};
            cardano::tx_out_data output{ .address_raw=uint8_vector(57, 0), .coin=1,
                .datum=cardano::datum_option_t{ uint8_vector(validator::undo_segment_t::frame_size, 0x45) } };
            output.address_raw[0] = cfg.shelley_network_id;
            utxo_update_list initial(1), spend(1);
            initial.front().try_emplace(id, std::move(output));
            spend.front().try_emplace(id);
            (void)ledger.process_updates(update_scope_t::epoch, { .utxos=std::move(initial) });
            validator::undo_history_t history;
            auto &segment = history.segments.emplace_back(0, 1, 1, 42);
            segment.records.emplace_back(ledger.process_updates(update_scope_t::epoch, { .utxos=std::move(spend) }));
            segment.records.emplace_back(ledger.vrf_process_updates({}));
            const auto disk = history.encode();
            struct disk_segment {
                using serialize = ::zpp::bits::members<4>;
                uint64_t begin, end;
                size_t num_blocks;
                std::vector<std::vector<uint8_vector>> records;
            };
            auto encoded = turbo::zpp::deserialize<std::vector<disk_segment>>(disk);
            expect(fatal(encoded.size() == 1 && encoded.front().records.size() == 2));
            expect(fatal(encoded.front().records.front().size() == 2));
            validator::undo_history_t restored;
            restored.load(disk, 1);
            expect(fatal(restored.segments.size() == 1 && restored.segments.front().records.size() == 2));
            for (size_t i = 0; i < segment.records.size(); ++i) {
                uint8_vector unpacked;
                for (const auto &frame: encoded.front().records[i])
                    unpacked << zstd::decompress(frame);
                expect_equal(unpacked, segment.records[i].encode());
                expect_equal(restored.segments.front().records[i].encode(), unpacked);
            }
            auto &first = encoded.front().records.front().front();
            first = validator::undo_segment_t::uncompressed_frame(zstd::decompress(first));
            auto fallback = turbo::zpp::serialize(encoded);
            fallback << crypto::blake2b::digest<cardano::block_hash>(fallback);
            restored.load(fallback, 1);
            restored.segments.front().revert(ledger);
        };
        "uncompressed undo frames span raw Zstd block boundaries"_test = [] {
            for (const size_t size: { 1U, 128U << 10, (128U << 10) + 1U, 4U << 20 }) {
                uint8_vector data(size, 0x5a);
                data.back() = 0xff;
                const auto frame = validator::undo_segment_t::uncompressed_frame(data);
                expect_equal(zstd::decompressed_size(frame), size);
                expect_equal(zstd::decompress(frame), data);
            }
        };
        "Dijkstra Praos imports, rollback and restart"_test = [] {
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
            const file::tmp_directory dir { "validator-dijkstra" };
            file_remover remover;
            const chunk_registry_settings_t settings { .continuous=true, .ccfg=cfg, .fr=remover };
            {
                chunk_registry cr { dir.path(), settings };
                expect_equal(cr.validator().state().utxos().size(), 2ULL);
                expect_equal(cr.validator().state().utxo_balance(), 30'000'000'900'000'000ULL);
                expect_equal(cr.validator().state().pool_stake_dist().at(pool_hash::from_hex(pool_id)).active_stake, 900'000'000ULL);
                cr.accept_anything_or_throw({}, points.back(), [&] { cr.add_buffer(0, uint8_vector { bytes }); });
                expect_equal(cr.valid_end_offset(), bytes.size());
                cr.save_state();
                expect(fatal(!cr.validator().snapshots().empty()));
            }
            {
                chunk_registry cr { dir.path(), settings };
                expect_equal(cr.tip(), optional_point { points.back() });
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
                chunk_registry cr { dir.path(), settings };
                expect_equal(cr.tip(), optional_point { points.at(10) });
                cr.save_state();
                expect(fatal(!cr.validator().snapshots().empty()));
            }
        };
        "a failed ledger update cannot contaminate the next import"_test = [] {
            const auto chain = gen_chain({ .height=1 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "1" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            uint8_vector address { 0x61 };
            address << crypto::blake2b::digest<key_hash>(crypto::ed25519::extract_vk(sk));
            block_producer block { sk, seed, vrf03_create_sk_from_seed(seed) };
            block.height = 1;
            block.slot = chain.tip->slot + 2;
            block.prev_hash = chain.tip->hash;
            block.vrf_nonce = chain.cardano_cfg.shelley_genesis_hash;
            block.txs.resize(2, block_producer::tx { .outputs={{address, 1}} });
            auto bytes = chain.data;
            bytes << block.cbor();
            const file::tmp_directory dir { "validator-duplicate-output" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .ccfg=chain.cardano_cfg } };
            const auto failure = cr.accept_progress({}, progress_point { block.slot }, [&] {
                cr.add_buffer(0, std::move(bytes));
            });
            expect(static_cast<bool>(failure));
            expect(cr.empty());
            cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, uint8_vector { chain.data }); });
            expect_equal(cr.tip(), chain.tip);
        };
        const auto temporary = test_directory("validator");
        const auto &data_dir = temporary.path();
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
        "a late undo encoding failure rolls back the affected group and saves the previous one"_test = [] {
            const file::tmp_directory dir{ "validator-undo-failure" };
            const auto chain = gen_chain({ .height=3 });
            const chunk_registry_settings_t settings{ .continuous=true, .ccfg=chain.cardano_cfg };
            const auto split = chain.blocks.front()->blk.raw().size();
            {
                chunk_registry cr{ dir.path(), settings };
                cardano::ledger::state ledger{ cr.config() };
                validator::undo_history_t history;
                auto &segment = history.segments.emplace_back(split, chain.data.size(), 2);
                segment.records.emplace_back(ledger.vrf_process_updates({}));
                const chunk_processor failing_checkpoint{ .prepare_tx=[&] {
                    if (cr.num_bytes() <= split)
                        return;
                    expect_equal(cr.valid_end_offset(), chain.data.size());
                    std::array<uint8_t, sizeof(uint32_t)> too_small{};
                    ::zpp::bits::out out{ too_small };
                    history.write(out, &cr.validation_tasks());
                } };
                cr.register_processor(failing_checkpoint);
                const auto failure = cr.accept_progress({}, *chain.tip, [&] {
                    cr.add_buffer(0, uint8_vector{ chain.blocks.front()->blk.raw() });
                    cr.add_buffer(split, uint8_vector{ static_cast<buffer>(chain.data).subbuf(split) });
                });
                cr.remove_processor(failing_checkpoint);
                expect(fatal(static_cast<bool>(failure)));
                expect(throws<std::system_error>([&] { std::rethrow_exception(failure); }));
                ledger.rollback(std::move(segment.records.front()));
                expect_equal(cr.valid_end_offset(), split);
                expect_equal(cr.validator().undo_window().segments, 1U);
                expect(!cr.validation_tasks().failed());
                const auto snapshots = cr.validator().snapshots();
                expect(fatal(snapshots.size() == 1));
                expect_equal(snapshots.front().end_offset, split);
            }
            chunk_registry restored{ dir.path(), settings };
            expect_equal(restored.num_bytes(), split);
            expect_equal(restored.valid_end_offset(), split);
            expect_equal(restored.validator().undo_window().segments, 1U);
            restored.truncate({});
            expect_equal(restored.valid_end_offset(), 0U);
            expect_equal(restored.validator().undo_window().segments, 0U);
        };
        "witness and undo admission counts two outstanding epochs independently of the security window"_test = [] {
            validator::undo_history_t history;
            const auto limit = history.max_inflight_epochs;
            expect_equal(limit, 2U);
            for (size_t i = 0; i < limit; ++i) {
                const auto epoch = 3 * i;
                expect(!history.full(0, epoch));
                for (size_t j = 0; j < 2; ++j) {
                    const auto begin = history.num_blocks;
                    history.segments.emplace_back(begin, begin + 2, 2, epoch);
                    history.num_blocks += 2;
                }
            }
            expect(!history.full(0, 3 * (limit - 1)));
            expect(history.full(0, 3 * limit));
            expect(history.full(3, 3 * limit));
            expect(!history.full(4, 3 * limit));
            history.prune(5, 3);
            expect_equal(history.segments.front().begin, 0U);
            history.prune(6, 3);
            expect_equal(history.segments.front().begin, 2U);
            expect(!history.full(6, 3 * limit));
        };
        "parser admission follows ledger work with a minimum of 50 chunks"_test = [] {
            static_assert(validator::validation_run::parse_window(1) == 50);
            static_assert(validator::validation_run::parse_window(24) == 50);
            static_assert(validator::validation_run::parse_window(34) == 51);
            static_assert(validator::validation_run::parse_window(35) == 52);
            scheduler sched{ 4 };
            validator::validation_run run{ sched };
            expect_equal(run.max_parse_chunks(), 50U);
            for (uint64_t end = 10; end <= 500; end += 10)
                expect(run.admit_parse(end));
            const auto blocked = [&](uint64_t offset, auto release, bool admitted) {
                std::latch started{ 1 };
                std::promise<bool> result;
                auto ready = result.get_future();
                std::jthread producer{ [&](std::stop_token stop) {
                    started.count_down();
                    result.set_value(run.admit_parse(offset, stop));
                } };
                started.wait();
                expect(ready.wait_for(std::chrono::milliseconds{ 10 }) == std::future_status::timeout);
                release(producer);
                expect(ready.wait_for(std::chrono::seconds{ 5 }) == std::future_status::ready);
                producer.request_stop();
                expect_equal(ready.get(), admitted);
            };
            run.continue_open_epoch(400, 500);
            blocked(510, [&](auto &) { run.taken_through(200); }, true);
            for (uint64_t end = 520; end <= 700; end += 10)
                expect(run.admit_parse(end));
            run.continue_open_epoch(400, 700);
            blocked(710, [&](auto &) { run.taken_through(400); }, true);
            for (uint64_t end = 720; end <= 900; end += 10)
                expect(run.admit_parse(end));
            run.continue_open_epoch(400, 890);
            blocked(910, [&](auto &) { run.continue_open_epoch(400, 900); }, true);
            blocked(920, [](auto &producer) { producer.request_stop(); }, false);
            blocked(920, [&](auto &) { run.fail(410, std::make_exception_ptr(error("bad witness"))); }, false);
            run.reset();
            for (uint64_t end = 1; end <= 50; ++end)
                expect(run.admit_parse(end));
            blocked(51, [&](auto &) { run.finish_parsing(); }, false);
        };
        "bulk parser hands off each complete epoch once across a full window"_test = [] {
            const auto &cfg = cardano::config::get();
            std::vector<uint64_t> slots;
            for (uint64_t i = 0; i < 60; ++i)
                slots.emplace_back(i * cfg.byron_epoch_length);
            const auto chain = gen_chain({ .slots=std::move(slots) });
            const file::tmp_directory dir{ "validator-bulk-window" };
            scheduler sched{ 4 };
            file_remover remover;
            chunk_registry cr{ dir.path(), { .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched } };
            progress_point target{ *chain.tip };
            target.height = chain.tip->height + cfg.shelley_security_param + 1;
            cr.accept_anything_or_throw({}, target, [&] {
                for (const auto &block: chain.blocks) {
                    const auto offset = cr.num_bytes();
                    expect(cr.validation_tasks().admit_parse(offset + block->blk.raw().size())) << fatal;
                    cr.add_buffer(offset, uint8_vector{ block->blk.raw() });
                }
            });
            expect_equal(cr.valid_end_offset(), chain.data.size());
            expect_equal(cr.validator().undo_window().segments, 3U);
        };
        "batch and single-block imports agree with a single chunk"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            const file::tmp_directory baseline_dir { "validator-shared-baseline" };
            chunk_registry baseline { baseline_dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg } };
            baseline.accept_anything_or_throw({}, *chain.tip, [&] { baseline.add_buffer(0, uint8_vector { chain.data }); });
            {
                const file::tmp_directory dir { "validator-shared-batch" };
                chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=true, .ccfg=chain.cardano_cfg } };
                cr.accept_anything_or_throw(cr.tip(), *chain.tip, [&] {
                    size_t offset = 0;
                    for (const auto &block: chain.blocks) {
                        const auto bytes = block->blk.raw();
                        cr.add_buffer(offset, uint8_vector { bytes });
                        offset += bytes.size();
                    }
                });
                expect_equal(cr.tip(), baseline.tip());
                expect(cr.validator().state() == baseline.validator().state());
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
            expect_equal(cr.validator().undo_window().segments, 0U);
            expect(cr.validator().snapshots().empty());
            expect(cr.empty());
            cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, uint8_vector { chain.data }); });
            expect_equal(cr.valid_end_offset(), chain.data.size());
        };
        "validation failures save complete undo groups and survive restart"_test = [] {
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
                bool same_chunk = false;
            };
            for (const auto test: { scenario {}, scenario { .committed_start=true },
                    scenario { .fail_first=true }, scenario { .fail_consensus=true },
                    scenario { .committed_start=true, .fail_recovery=true }, scenario { .drain_failure=true },
                    scenario { .same_chunk=true }, scenario { .fail_consensus=true, .same_chunk=true } }) {
                const file::tmp_directory dir { "validator-full-prefix-recovery" };
                const file::tmp_directory baseline_dir { "validator-full-prefix-baseline" };
                const chunk_registry_settings_t settings { .continuous=true, .ccfg=chain.cardano_cfg };
                const optional_point expected = test.fail_first ? optional_point {}
                    : optional_point { test.fail_recovery || test.same_chunk ? start : prefix };
                chunk_registry baseline { baseline_dir.path(), settings };
                cardano::ledger::state expected_state { chain.cardano_cfg };
                if (expected) {
                    baseline.accept_anything_or_throw({}, *expected, [&] {
                        baseline.add_buffer(0, uint8_vector { static_cast<buffer>(chain.data).subbuf(0, expected->end_offset) });
                    });
                    baseline.save_state();
                    const auto snapshots = baseline.validator().snapshots();
                    expect(fatal(snapshots.size() == 1));
                    const auto *snap = &snapshots.front();
                    expect_equal(snap->end_offset, expected->end_offset);
                    baseline.validator().load_snapshot(expected_state, *snap);
                }
                block_producer block { sk, seed, vrf03_create_sk_from_seed(seed) };
                block.height = test.fail_first ? 0 : 2;
                block.slot = test.fail_first ? 0 : test.same_chunk ? prefix.slot + 1 : chain.cardano_cfg.shelley_epoch_length;
                block.prev_hash = test.fail_first ? chain.cardano_cfg.byron_genesis_hash : prefix.hash;
                block.vrf_nonce = test.fail_consensus ? cardano::vrf_nonce {} : chain.cardano_cfg.shelley_genesis_hash;
                if (!test.fail_consensus)
                    block.txs.push_back({ { { {}, 0, sk, vk } }, {} });
                const auto bytes = block.cbor();
                const parsed_block parsed { bytes, chain.cardano_cfg };
                progress_point target { point { parsed.blk->hash(), block.slot, block.height,
                    (test.fail_first ? 0 : prefix.end_offset) + bytes.size() } };
                if (!test.same_chunk)
                    target.height = block.height + chain.cardano_cfg.shelley_security_param + 1;
                {
                    chunk_registry cr { dir.path(), settings };
                    if (test.committed_start) {
                        cr.accept_anything_or_throw({}, start, [&] {
                            cr.add_buffer(0, uint8_vector { chain.blocks.front()->blk.raw() });
                        });
                        if (test.fail_recovery)
                            expect(cr.validator().snapshots().empty());
                        else
                            cr.save_state();
                    }
                    bool recovery_attempted = false;
                    chunk_processor observer {
                        .truncate=[&](const auto &tip, bool track) {
                            if (!track && tip == optional_point { test.same_chunk ? start : prefix })
                                recovery_attempted = true;
                        },
                        .stage_tx=[&] {
                            if (test.fail_recovery)
                                throw error("injected Full prefix recovery failure");
                        }
                    };
                    cr.register_processor(observer);
                    const auto failure = cr.accept_progress(cr.tip(), target, [&] {
                        if (test.same_chunk) {
                            cr.add_buffer(0, uint8_vector{ chain.blocks.front()->blk.raw() });
                            uint8_vector tail{ chain.blocks.back()->blk.raw() };
                            tail << bytes;
                            cr.add_buffer(cr.num_bytes(), std::move(tail));
                            return;
                        }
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
                        const auto snapshots = cr.validator().snapshots();
                        expect(fatal(snapshots.size() == 1));
                        const auto *snap = &snapshots.front();
                        expect_equal(snap->end_offset, expected->end_offset);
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
                const file::tmp_directory dir { "validator-ledger-reconstruction" };
                file_remover remover;
                const chunk_registry_settings_t settings {
                    .continuous=continuous, .ccfg=chain.cardano_cfg, .fr=remover
                };
                cardano::ledger::state expected { chain.cardano_cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                cardano::optional_point target;
                {
                    chunk_registry cr { dir.path(), settings };
                    cr.accept_anything_or_throw({}, *chain.tip, [&] {
                        cr.add_buffer(0, uint8_vector { chain.data });
                    });
                    cr.save_state();
                    target = cr.tip();
                    cr.validator().load_snapshot(expected, *cr.validator().snapshots().rbegin());
                }
                json::save_pretty(dir.path() + "/validate/state.json", json::array {});
                chunk_registry recovered { dir.path(), settings };
                expect_equal(recovered.tip(), target);
                expect_equal(recovered.valid_end_offset(), target->end_offset);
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
                {
                    chunk_registry cr { dir.path(), chunk_registry_settings_t { .continuous=continuous, .ccfg=cfg, .fr=remover } };
                    expect_equal(cr.tip(), final_tip);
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
            expect(fatal(cr.validator().snapshots().size() == 1));
            expect_equal(cr.validator().snapshots().front().end_offset, cr.valid_end_offset());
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
            expect(fatal(cr.validator().snapshots().size() == 1));
            expect_equal(cr.validator().snapshots().front().end_offset, expected_size);
            expect(cr.valid_end_offset() < chain1.data.size()) << cr.valid_end_offset();
            expect(!cr.chunks().empty());
            if (!cr.chunks().empty()) {
                const auto &stored_chunk = cr.chunks().begin()->second;
                expect_equal(expected_size, stored_chunk.data_size);
                expect_equal(crypto::blake2b::digest<cardano::block_hash>(expected_data), stored_chunk.data_hash);
                expect(zstd::read(cr.full_path(stored_chunk.rel_path())) == expected_data);
            }
        };
        "snapshot cadence follows the security window"_test = [] {
            using policy = validator::snapshot_policy;
            expect(!policy::due(100, 103, 90, 2));
            expect(policy::due(100, 102, 97, 2));
            expect(!policy::due(100, 102, 98, 2));
            expect(!policy::due(100, 100, 100, 2));
            expect(policy::due(100, {}, 97, 2));
            expect(!policy::due(2, {}, {}, 2));
            expect(policy::due(3, {}, {}, 2));
        };
        "one checkpoint retains the security window across restart"_test = [] {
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
                    .continuous=continuous, .ccfg=cfg, .fr=remover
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
                        expect_equal(points.size(), 1);
                    }
                    cr.save_state();
                    const auto points = snapshot_points(cr);
                    expect(fatal(points.size() == 1));
                    expect_equal(points.front(), tips.at(8));
                    cr.save_state();
                    expect_equal(snapshot_points(cr), points);
                    size_t files = 0;
                    for (const auto &entry: std::filesystem::directory_iterator(dir.path() + "/validate"))
                        if (entry.path().filename().string().starts_with("ledger-") && entry.path().extension() == ".bin")
                            ++files;
                    expect_equal(files, 1);
                }
                {
                    chunk_registry reopened{ dir.path(), registry_settings };
                    expect_equal(reopened.tip(), cardano::optional_point{ tips.at(8) });
                    const auto window = reopened.validator().undo_window();
                    expect_equal(window.begin_offset, tips.at(6).end_offset);
                    expect_equal(window.segments, 2);
                    reopened.truncate(tips.at(6));
                    expect_equal(reopened.tip(), cardano::optional_point{ tips.at(6) });
                    expect_equal(reopened.validator().state().end_offset(), tips.at(6).end_offset);
                }
                chunk_registry restored { dir.path(), registry_settings };
                expect_equal(restored.tip(), cardano::optional_point{ tips.at(6) });
                const auto window = restored.validator().undo_window();
                expect(window.segments > 0);
                expect(window.begin_offset <= tips.at(4).end_offset);
                restored.save_state();
                const auto points = snapshot_points(restored);
                expect(fatal(points.size() == 1));
                expect_equal(points.front(), tips.at(6));
                for (const auto &point: points) {
                    cardano::ledger::state saved { cfg, scheduler::get(), cardano::ledger::state::init_mode::empty };
                    restored.validator().load_snapshot(saved, restored.validator().snapshots().front());
                    expect_equal(saved.end_offset(), point.end_offset);
                    expect_equal(saved.valid_end_offset(), point.end_offset);
                }
            }
        };
        "catch-up publishes only the final validated checkpoint"_test = [] {
            const auto initial = gen_chain({ .height=0 });
            auto genesis = initial.cfg.at("shelley-genesis").json();
            genesis["securityParam"] = 2;
            mock_chain_config settings { .height=9 };
            settings.cfg.emplace("shelley-genesis", std::move(genesis));
            const auto chain = gen_chain(settings);
            const file::tmp_directory dir { "validator-window-entry" };
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .ccfg=chain.cardano_cfg } };
            progress_point target { *chain.tip };
            target.final_snapshot = true;
            cr.accept_anything_or_throw({}, target, [&] {
                for (size_t i = 0; i + 1 < chain.blocks.size(); ++i)
                    cr.add_buffer(cr.num_bytes(), uint8_vector{ chain.blocks[i]->blk.raw() });
            });
            expect(cr.validator().snapshots().empty());
            cr.before_commit([&] {
                expect(json::load(dir.path() + "/validate/state.json").as_array().empty());
                expect_equal(cr.validator().snapshots().size(), 1U);
            });
            cr.accept_anything_or_throw(cr.tip(), target, [&] {
                cr.add_buffer(cr.num_bytes(), uint8_vector{ chain.blocks.back()->blk.raw() });
            });
            cr.before_commit({});
            const auto points = snapshot_points(cr);
            expect(fatal(points.size() == 1));
            expect_equal(points.front(), *cr.tip());
            std::map<std::filesystem::path, std::filesystem::file_time_type> snapshots;
            for (const auto &entry: std::filesystem::directory_iterator(dir.path() + "/validate"))
                if (entry.path().extension() == ".bin")
                    snapshots.emplace(entry.path(), entry.last_write_time());
            expect_equal(snapshots.size(), 1);
            cr.save_state();
            for (const auto &[path, modified]: snapshots)
                expect(std::filesystem::exists(path) && std::filesystem::last_write_time(path) == modified);
        };
        "explicit startup revalidation visits each selected block once"_test = [] {
            const auto &cfg = cardano::config::get();
            const auto length = cfg.shelley_epoch_length;
            const auto chain = gen_chain({ .slots={ 0, cfg.byron_epoch_length + 2, length + 2, length + 4, 2 * length, 3 * length, 4 * length } });
            scheduler sched{ 4 };
            for (const bool indexed: { false, true }) {
                const file::tmp_directory dir { "validator-single-replay" };
                file_remover remover;
                storage::chunk_fixture_t fixture { dir.path(), chain.cardano_cfg };
                uint64_t offset = 0;
                for (const auto &block: chain.blocks) {
                    fixture.add(offset, block->blk.raw());
                    offset += block->blk.raw().size();
                }
                if (indexed) {
                    fixture.save_unvalidated();
                    auto old = validator::snapshot { 4, offset, chain.tip->slot, true }.to_json();
                    old["formatVersion"] = validator::metadata_version - 1;
                    std::filesystem::create_directories(dir.path() + "/validate");
                    json::save_pretty(dir.path() + "/validate/state.json", json::array { old });
                }
                std::atomic_size_t visits = 0;
                const chunk_processor observer { .on_block_validate=[&](const auto &) { ++visits; } };
                chunk_registry_settings_t settings { .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched,
                    .revalidate=revalidation_t { {}, &observer } };
                {
                    chunk_registry cr { dir.path(), settings };
                    expect_equal(visits.load(), chain.blocks.size());
                    expect_equal(cr.tip(), chain.tip);
                    expect_equal(cr.valid_end_offset(), chain.data.size());
                }
                if (!indexed)
                    std::filesystem::remove(dir.path() + "/compressed/state.bin");
                visits = 0;
                settings.revalidate->max_epoch = 0;
                {
                    chunk_registry cr { dir.path(), settings };
                    expect_equal(visits.load(), 2U);
                    expect_equal(cr.max_slot(), cfg.byron_epoch_length + 2);
                }
                settings.revalidate.reset();
                chunk_registry reopened { dir.path(), settings };
                expect_equal(reopened.num_blocks(), 2U);
                expect_equal(reopened.valid_end_offset(), reopened.num_bytes());
            }
        };
        "startup VRF failure saves the validated boundary and retains the original chain"_test = [] {
            const file::tmp_directory dir{ "validator-startup-failure" };
            const auto chain = gen_chain({ .height=1 });
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view{ "1" });
            block_producer bad{ crypto::ed25519::create_sk_from_seed(seed), seed, vrf03_create_sk_from_seed(seed) };
            bad.height = 1;
            bad.slot = chain.cardano_cfg.shelley_epoch_length;
            bad.prev_hash = chain.tip->hash;
            bad.vrf_nonce = cardano::vrf_nonce{};
            file_remover remover;
            const chunk_registry_settings_t settings{ .ccfg=chain.cardano_cfg, .fr=remover };
            storage::chunk_fixture_t fixture { dir.path(), chain.cardano_cfg };
            fixture.add(0, chain.data);
            fixture.add(chain.data.size(), bad.cbor());
            fixture.save_unvalidated();
            expect(throws([&] {
                chunk_registry reader { dir.path(), chunk_registry_settings_t {
                    .mode=chunk_registry::mode::store, .ccfg=chain.cardano_cfg, .fr=remover } };
            }));
            expect(throws([&] { chunk_registry failed{ dir.path(), settings }; }));
            const auto metadata = json::load(dir.path() + "/validate/state.json");
            expect(fatal(metadata.as_array().size() == 1));
            const auto snap = validator::snapshot::from_json(metadata.as_array().front());
            expect_equal(snap.end_offset, chain.data.size());
            expect(std::filesystem::exists(dir.path() + "/compressed/revalidate-source.bin"));
            remover.remove();
            {
                auto reopened = std::make_shared<chunk_registry>(dir.path(), settings);
                expect_equal(reopened->num_blocks(), 1U);
                expect_equal(reopened->valid_end_offset(), chain.data.size());
                expect(throws([&] { reopened->revalidate_epochs(); }));
                cardano::network::chain_source source { reopened };
                expect_equal(source.current()->tip, chain.tip);
                expect_equal(source.current()->chunks.size(), 1U);
            }
            // An interrupted replay has a retained source but no failure marker.
            expect(std::filesystem::remove(dir.path() + "/compressed/revalidate-failed"));
            chunk_registry capped { dir.path(), { .ccfg=chain.cardano_cfg, .fr=remover, .revalidate=revalidation_t { 0 } } };
            expect_equal(capped.tip(), chain.tip);
            expect(!std::filesystem::exists(dir.path() + "/compressed/revalidate-source.bin"));
            expect(!std::filesystem::exists(dir.path() + "/compressed/revalidate-failed"));
        };
        "failed revalidation checkpoints complete groups and preserves the replay source"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            const auto split = chain.blocks.front()->blk.raw().size();
            for (const bool late: { false, true }) {
                const file::tmp_directory dir{ "validator-replay-failure" };
                const auto source = dir.path() + "/compressed/revalidate-source.bin";
                file_remover remover;
                const chunk_registry_settings_t settings{ .ccfg=chain.cardano_cfg, .fr=remover };
                optional_point target;
                {
                    chunk_registry cr{ dir.path(), settings };
                    cr.accept_anything_or_throw({}, *chain.tip, [&] {
                        if (late)
                            cr.add_buffer(0, uint8_vector{ chain.blocks.front()->blk.raw() });
                        const auto offset = cr.num_bytes();
                        cr.add_buffer(offset, uint8_vector{ static_cast<buffer>(chain.data).subbuf(offset) });
                    });
                    target = cr.tip();
                    const chunk_processor fault{
                        .prepare_tx=[&] {
                            if (late && cr.num_bytes() > split) {
                                const auto failure = std::make_exception_ptr(std::logic_error{ "late validation failure" });
                                cr.validation_tasks().fail(split, failure);
                                std::rethrow_exception(failure);
                            }
                        },
                        .on_block_validate=[&](const auto &block) {
                            if (!late && block.offset() == split)
                                throw std::logic_error{ "replay parser failure" };
                        }
                    };
                    cr.register_processor(fault);
                    expect(throws([&] { cr.revalidate(target); }));
                    cr.remove_processor(fault);
                    expect(!cr.tx());
                    expect_equal(cr.num_bytes(), split);
                    expect_equal(cr.valid_end_offset(), split);
                    expect_equal(cr.validator().undo_window().segments, 1U);
                    const auto snapshots = cr.validator().snapshots();
                    expect(fatal(snapshots.size() == 1));
                    expect_equal(snapshots.front().end_offset, split);
                    expect(std::filesystem::exists(source));
                }
                remover.remove();
                chunk_registry reopened{ dir.path(), settings };
                expect_equal(reopened.num_bytes(), split);
                expect_equal(reopened.valid_end_offset(), split);
                reopened.maintenance(true);
                expect_equal(reopened.tip(), target);
                expect(!std::filesystem::exists(source));
                expect(!std::filesystem::exists(dir.path() + "/compressed/revalidate-failed"));
            }
        };
        "a parser failure still lets earlier groups finish"_test = [] {
            const file::tmp_directory dir{ "validator-out-of-order-failure" };
            const auto chain = gen_chain({ .height=3 });
            chunk_registry cr{ dir.path(), chunk_registry_settings_t{ .ccfg=chain.cardano_cfg } };
            const auto first = chain.blocks.front()->blk.raw();
            bool ran_later = false;
            const auto failure = cr.accept_progress({}, *chain.tip, [&] {
                cr.submit_parse(first.size(), 100, [] { throw std::logic_error{ "invalid second fragment" }; });
                cr.sched().process();
                cr.submit_parse(0, 100, [&] { cr.add_buffer(0, uint8_vector{ first }); });
                cr.submit_parse(first.size() + 1, 100, [&] { ran_later = true; });
            });
            expect(fatal(static_cast<bool>(failure)));
            expect(throws<std::logic_error>([&] { std::rethrow_exception(failure); }));
            expect(!ran_later);
            expect_equal(cr.valid_end_offset(), first.size());
            expect(fatal(cr.validator().snapshots().size() == 1));
            expect_equal(cr.validator().snapshots().front().end_offset, first.size());
        };
        "failure in the first replay group leaves genesis committed until retry"_test = [] {
            const file::tmp_directory dir{ "validator-first-replay-failure" };
            const auto chain = gen_chain({ .height=2 });
            const chunk_registry_settings_t settings{ .ccfg=chain.cardano_cfg };
            {
                chunk_registry cr{ dir.path(), settings };
                cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, chain.data); });
                const chunk_processor fault{ .on_block_validate=[](const auto &) {
                    throw std::logic_error{ "invalid first block" };
                } };
                cr.register_processor(fault);
                expect(throws([&] { cr.revalidate(cr.tip()); }));
                cr.remove_processor(fault);
                expect(cr.empty());
                expect(!cr.tx());
            }
            chunk_registry reopened{ dir.path(), settings };
            expect(reopened.empty());
            reopened.maintenance(true);
            expect_equal(reopened.tip(), chain.tip);
        };
        "revalidation commits recoverable prefixes without losing unread chunks"_test = [] {
            const auto length = cardano::config::get().shelley_epoch_length;
            const auto chain = gen_chain({ .slots={ 0, 2, length, length + 2, 2 * length, 2 * length + 2 } });
            for (const size_t interrupt_at: { 0, 1, 2 }) {
                const file::tmp_directory dir { "validator-revalidate-prefix" };
                file_remover remover;
                const chunk_registry_settings_t settings { .ccfg=chain.cardano_cfg, .fr=remover };
                std::vector<std::string> source_paths;
                cardano::optional_point target;
                const auto source = dir.path() + "/compressed/revalidate-source.bin";
                {
                    chunk_registry cr { dir.path(), settings };
                    cr.accept_anything_or_throw({}, *chain.tip, [&] {
                        for (const auto &block: chain.blocks)
                            cr.add_buffer(cr.num_bytes(), uint8_vector { block->blk.raw() });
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
                        expect_equal(snapshot_points(cr).size(), 1);
                        expect(!std::filesystem::exists(source));
                    }
                    cr.before_commit({});
                    if (!interrupt_at) {
                        cr.revalidate_epochs(0);
                        expect_equal(cr.tip(), cardano::optional_point{ first_epoch_tip });
                        expect_equal(cr.valid_end_offset(), first_epoch_tip.end_offset);
                    }
                }
                if (interrupt_at) {
                    remover.remove();
                    for (const auto &path: source_paths) {
                        expect(std::filesystem::exists(path));
                    }
                    chunk_registry recovered { dir.path(), settings };
                    expect_equal(recovered.tip(), target);
                    expect_equal(recovered.validator().state().end_offset(), target->end_offset);
                    expect(!std::filesystem::exists(source));
                }
            }
        };
        "replay rediscovers Shelley before closing a fragmented epoch"_test = [] {
            const auto &defaults = cardano::config::get();
            const auto chain = gen_chain({ .slots={ 0, defaults.byron_epoch_length + 2, defaults.shelley_epoch_length + 2 } });
            const auto &cfg = chain.cardano_cfg;
            expect(!cfg.shelley_start_known());
            const file::tmp_directory dir { "validator-replay-shelley-boundary" };
            file_remover remover;
            const chunk_registry_settings_t settings { .continuous=true, .ccfg=cfg, .fr=remover };
            cardano::optional_point target;
            {
                chunk_registry cr { dir.path(), settings };
                cr.accept_anything_or_throw({}, *chain.tip, [&] {
                    for (const auto &block: chain.blocks)
                        cr.add_buffer(cr.num_bytes(), uint8_vector { block->blk.raw() });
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
            chunk_registry cr { dir.path(), chunk_registry_settings_t { .ccfg=chain.cardano_cfg } };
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
        "startup reconciles ledger snapshots"_test = [] {
            const auto chain = gen_chain({ .height=3 });
            scheduler sched { 4 };
            const auto baseline_dir = test_directory("validator-base");
            cardano::ledger::state expected_ledger { chain.cardano_cfg, sched, cardano::ledger::state::init_mode::empty };
            {
                file_remover remover;
                chunk_registry baseline { baseline_dir.path() + "/reference", chunk_registry_settings_t {
                    .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched } };
                baseline.accept_anything_or_throw({}, *chain.tip, [&] { baseline.add_buffer(0, chain.data); });
                baseline.save_state();
                baseline.validator().load_snapshot(expected_ledger, *baseline.validator().snapshots().rbegin());
            }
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
                return path;
            };
            const auto saved_baseline = prepare(baseline_dir.path() + "/saved", true);
            const auto older_baseline = prepare(baseline_dir.path() + "/older", false);
            for (const std::string_view damage: { "older snapshot", "missing ledger metadata",
                    "malformed ledger metadata", "invalid ledger entry", "missing latest snapshot",
                    "corrupt latest snapshot", "corrupt undo", "wrong snapshot branch", "legacy snapshot metadata",
                    "outdated version" }) {
                const auto &source = damage == "older snapshot" ? older_baseline : saved_baseline;
                const auto dir = test_directory("validator-case");
                std::filesystem::copy(source, dir.path(), std::filesystem::copy_options::recursive);
                file_remover remover;
                const chunk_registry_settings_t settings { .ccfg=chain.cardano_cfg, .fr=remover, .sched=sched };
                const auto ledger_path = dir.path() + "/validate/state.json";
                auto ledger_state = json::load(ledger_path).as_array();
                if (damage == "missing ledger metadata") {
                    std::filesystem::remove(ledger_path);
                } else if (damage == "malformed ledger metadata") {
                    file::write(ledger_path, std::string_view { "[" });
                } else if (damage == "invalid ledger entry") {
                    ledger_state.back() = json::object {};
                    json::save_pretty(ledger_path, ledger_state);
                } else if (damage == "corrupt undo") {
                    const auto offset = json::value_to<uint64_t>(ledger_state.back().at("endOffset"));
                    const auto path = dir.path() + fmt::format("/validate/ledger-{:013}.bin", offset);
                    cardano::ledger::state ledger{ chain.cardano_cfg, sched, cardano::ledger::state::init_mode::empty };
                    uint8_vector history{};
                    ledger.load_zpp(path, [&](buffer bytes) { history.assign(bytes.begin(), bytes.end()); });
                    expect(fatal(!history.empty()));
                    history.back() ^= 1;
                    ledger.save_zpp(path, [&] { return std::move(history); });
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
                } else if (damage == "outdated version") {
                    ledger_state.back().as_object()["formatVersion"] = validator::metadata_version - 1;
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
                    expect(recovered.validator().state() == expected_ledger) << damage;
                    cardano::ledger::state saved { chain.cardano_cfg, sched, cardano::ledger::state::init_mode::empty };
                    expect(fatal(!recovered.validator().snapshots().empty()));
                    recovered.validator().load_snapshot(saved, *recovered.validator().snapshots().rbegin());
                    expect(saved == expected_ledger) << damage;
                    if (damage == "outdated version")
                        expect_equal(json::value_to<uint64_t>(json::load(ledger_path).as_array().back().at("formatVersion")),
                            validator::metadata_version);
                    if (damage == "wrong snapshot branch") {
                        const auto &latest = *recovered.validator().snapshots().rbegin();
                        expect(latest.block_hash == std::optional<cardano::block_hash> { chain.tip->hash });
                    }
                }
                chunk_registry reopened { dir.path(), settings };
                expect_equal(reopened.tip(), chain.tip, damage);
                expect(reopened.validator().state() == expected_ledger) << damage;
            }
        };
        "failed checkpoint publication preserves the previous snapshot"_test = [] {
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
                expect(fatal(cr.validator().snapshots().size() == 1));
                const auto previous = cr.validator().snapshots().front();
                const auto metadata = dir.path() + "/validate/state.json";
                const auto original = file::read(metadata);
                // The snapshot binary can publish, but its metadata write must fail.
                std::filesystem::create_directory(metadata + ".tmp");
                expect(throws([&] { cr.save_state(); }));
                expect(fatal(cr.validator().snapshots().size() == 1));
                expect(cr.validator().snapshots().front() == previous);
                expect(file::read(metadata) == original);
                remover.remove();
                for (const auto &snap: cr.validator().snapshots()) {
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
        "snapshot provenance"_test = [] {
            const validator::snapshot original { 7, 1234, 567, true };
            expect_equal(original, validator::snapshot::from_json(original.to_json()));
            auto identified = original;
            identified.block_hash = cardano::block_hash::from_hex(
                "1111111111111111111111111111111111111111111111111111111111111111");
            expect_equal(identified, validator::snapshot::from_json(identified.to_json()));
            auto without_hash = identified.to_json();
            without_hash.erase("blockHash");
            expect(throws([&] { validator::snapshot::from_json(without_hash); }));
            validator::snapshot zero { 0, 0, 0, false };
            zero.block_hash = *identified.block_hash;
            expect(!zero.matches({}));
        };
    };
};
