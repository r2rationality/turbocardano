/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/common/block-producer.hpp>
#include <turbo/history.hpp>
#include <turbo/storage/test.hpp>

using namespace turbo;

suite history_suite = [] {
    "history"_test = [] {
        "sample stake balance without indexes"_test = [] {
            scheduler sched { 4 };
            const chunk_registry cr { storage::sample_registry_path(), chunk_registry_settings_t {
                .mode=chunk_registry::mode::store, .sched=sched
            } };
            const cardano::address_buf raw { "stake1uxw70wgydj63u4faymujuunnu9w2976pfeh89lnqcw03pksulgcrg" };
            const auto hist = reconstructor { cr }.find_history(cardano::address { raw }.stake_id());
            expect_equal(hist.transactions.size(), 2);
            expect_equal(hist.balance, cardano::amount { 32476258673 });
            expect_equal(hist.last_slot, cr.max_slot());
        };

        "spends across chunks and collateral returns within a block"_test = [] {
            using namespace cardano;
            auto cfg = cardano::config::get();
            cfg.set_shelley_start_epoch(0);
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "history" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vk = crypto::ed25519::extract_vk(sk);
            uint8_vector base { 0x01 };
            base << crypto::blake2b::digest<key_hash>(vk) << key_hash {};
            auto scripts = base;
            scripts[0] = 0x31;
            block_producer block { sk, seed, vrf03_create_sk_from_seed(seed) };
            block.prev_hash = cfg.byron_genesis_hash;
            block.txs.push_back({ .outputs={{base, 10}, {base, 20}, {scripts, 40}} });
            const auto bytes = block.cbor();
            const parsed_block first { bytes, cfg };
            const auto hash = first.blk->txs().front()->hash();

            block.prev_hash = first.blk->hash();
            block.height = 1;
            block.slot = 2;
            block.txs.clear();
            block.txs.push_back({ .inputs={{hash, 0, sk, vk}}, .outputs={{base, 1000}},
                .collateral={{hash, 1, sk, vk}}, .collateral_return=block_producer::tx_output { base, 15 }, .invalid=true });
            const parsed_block partial { block.cbor(), cfg };
            const auto failed_hash = partial.blk->txs().front()->hash();
            block.txs.push_back({ .inputs={{failed_hash, 1, sk, vk}}, .outputs={{base, 12}} });
            const auto dir = test_directory("history-scan");
            storage::chunk_fixture_t fixture { dir.path(), cfg };
            fixture.add(0, bytes);
            fixture.add(bytes.size(), block.cbor());
            fixture.save();

            scheduler sched { 4 };
            const chunk_registry cr { dir.path(), chunk_registry_settings_t {
                .mode=chunk_registry::mode::store, .ccfg=cfg, .sched=sched
            } };
            const reconstructor r { cr };
            const auto check = [](const auto &hist) {
                expect(fatal(hist.transactions.size() == 3));
                expect_equal(hist.total_tx_outputs, 4);
                expect_equal(hist.total_tx_outputs_unspent, 2);
                expect_equal(hist.balance.coins, 22);
                auto it = hist.transactions.begin();
                expect_equal(it->second.change.at("ADA"), 30);
                expect_equal((++it)->second.change.at("ADA"), -5);
                expect_equal((++it)->second.change.at("ADA"), -3);
            };
            check(r.find_history(cardano::address { base }.stake_id()));
            check(r.find_history(cardano::address { base }.pay_id()));
            expect_equal(r.find_history(cardano::address { scripts }.stake_id()).balance.coins, 40);
            expect_equal(r.find_history(cardano::address { scripts }.pay_id()).balance.coins, 40);
            expect(r.find_history(stake_ident { crypto::blake2b::digest<key_hash>(vk), false }).transactions.empty());
            const std::array ids { cardano::address { base }.stake_id(), cardano::address { scripts }.stake_id() };
            const auto histories = r.find_stake_histories(ids);
            check(histories.at(ids.front()));
            expect_equal(histories.at(ids.back()).balance.coins, 40);
            const auto info = r.find_tx(failed_hash);
            expect(fatal(info.has_value()));
            expect(info->contains(fmt::format("{}", failed_hash)));
            expect(!r.find_tx(tx_hash {}));
            expect(!std::filesystem::exists(cr.data_dir() / "index"));
        };
    };
};
