/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <array>
#include <atomic>
#include <future>
#include <turbo/common/test.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/common/block-producer.hpp>
#include <turbo/cardano/ledger/rules/utxos/transition.hpp>
#include <turbo/index/timed-update.hpp>
#include <turbo/storage/test.hpp>
#include <turbo/sync/mocks.hpp>
#include <turbo/txwit/preparation.hpp>
#include <turbo/txwit/reference-inputs.hpp>
#include <turbo/validator-undo.hpp>
#include "validator.hpp"
#include "turbo/chunk-registry.hpp"

namespace {
    using namespace turbo;
}

suite txwit_validator_suite = [] {
    "preparation partitions follow indexed block bytes across an epoch"_test = [] {
        const auto make_chunk = [](uint64_t offset, uint8_t era, size_t count, uint32_t size) {
            storage::chunk_info chunk{ .offset=offset };
            for (size_t i = 0; i < count; ++i) {
                chunk.blocks.push_back({ .offset=chunk.end_offset(), .size=size, .era=era });
                chunk.data_size += size;
            }
            return chunk;
        };
        auto byron = make_chunk(1000, 1, 512, 16);
        byron.blocks.front().era = 0;
        std::array<size_t, 1> single{};
        txwit::plan_preparation(storage::chunk_cptr_list{ &byron }, single);
        expect_equal(single.front(), 256U);
        const auto cuts = txwit::preparation_offsets(byron, single.front());
        expect_equal(cuts.size(), 257U);
        for (size_t i = 0; i < cuts.size(); ++i)
            expect_equal(cuts[i], i * 32);

        auto first = make_chunk(byron.end_offset(), 2, 512, 16);
        auto second = make_chunk(first.end_offset(), 7, 512, 48);
        std::array<size_t, 2> counts{};
        txwit::plan_preparation(storage::chunk_cptr_list{ &first, &second }, counts);
        expect_equal(counts[0], 64U);
        expect_equal(counts[1], 192U);
        auto skewed = make_chunk(123, 6, 4, 10);
        skewed.blocks.back().size = 30;
        skewed.data_size += 20;
        expect(txwit::preparation_offsets(skewed, 2) == std::vector<size_t>{ 0, 30, 60 });
        txwit::plan_preparation(storage::chunk_cptr_list{ &skewed }, single);
        expect_equal(single.front(), 4U);
        ++skewed.blocks[1].offset;
        expect(throws([&] { (void)txwit::preparation_offsets(skewed, 4); }));
    };

    "Plutus reference snapshots are shared within a batch and survive ledger changes"_test = [] {
        using namespace cardano;
        const tx_out_ref id{ {}, 1 };
        tx_out_data output{ .coin=42 };
        output.script_ref.emplace(script_type::plutus_v2, uint8_vector::from_hex("450100002499"));
        txwit::reference_inputs::snapshot retained;
        {
            txwit::reference_inputs refs;
            std::atomic_size_t reads = 0;
            const auto resolve = [&]() -> const tx_out_data & {
                ++reads;
                return output;
            };
            std::array<std::future<txwit::reference_inputs::snapshot>, 4> workers;
            for (auto &worker: workers)
                worker = std::async(std::launch::async, [&] { return refs.get(id, resolve); });
            for (auto &worker: workers) {
                const auto snapshot = worker.get();
                if (!retained)
                    retained = snapshot;
                expect(snapshot == retained);
            }
            expect_equal(reads.load(), 1U);
            expect(refs.get({ {}, 2 }, resolve) != retained);
            expect(retained->data.script_ref->span().data() == output.script_ref->span().data());
        }
        output = tx_out_data{ .coin=43 };
        txwit::reference_inputs next;
        expect_equal(next.get(id, [&] { return output; })->data.coin, 43U);
        expect_equal(retained->data.coin, 42U);
        expect(retained->data.script_ref.has_value());
    };
    "txwit::validator"_test = [] {
        static const std::string src_dir { turbo::storage::sample_registry_path() };
        const chunk_registry cr { src_dir, chunk_registry_settings_t { .mode=chunk_registry::mode::store } };
        const cardano::optional_point target { cr.find_block_by_slot(7167).point() };
        expect_equal(txwit::validate(cr, {}, target), target);

        "witness selection requires at least one check"_test = [] {
            expect(txwit::witness_type_from_str("all") == txwit::witness_type::all);
            expect(txwit::witness_type_from_str("vkey") == txwit::witness_type::vkey);
            expect(txwit::witness_type_from_str("script") == txwit::witness_type::script);
            expect(throws([] { txwit::witness_type_from_str("none"); }));
        };

        "Dijkstra witness failure cannot be swallowed by the error callback"_test = [] {
            using namespace cardano;
            const configs_dir files { configs_dir::network_path("musashi") };
            const cardano::config cfg { files };
            cbor::encoder body {};
            body.array(3).array(1).array(4)
                .map(3).uint(0).array(1).array(2).bytes(tx_hash {}).uint(0)
                .uint(1).array(0).uint(2).uint(0)
                .map(1).uint(0).array(1).array(2).bytes(vkey {}).bytes(signature {})
                .s_null().boolean(true).s_null().s_null();
            cbor::encoder block {};
            block.array(2).uint(8).array(2).array(2).array(12)
                .uint(0).uint(0).s_null().bytes(vkey {}).bytes(vrf_vkey {})
                .array(2).bytes(vrf_result {}).bytes(vrf_proof {}).uint(body.cbor().size())
                .bytes(crypto::blake2b::digest<block_hash>(body.cbor()))
                .array(4).bytes(kes_vkey {}).uint(0).uint(0).bytes(signature {})
                .array(2).uint(12).uint(0).boolean(false).s_null()
                .bytes(cardano_kes_signature_data {}).raw_cbor(body.cbor());
            const file::tmp_directory dir { "dijkstra-invalid-witness" };
            storage::chunk_fixture_t fixture { dir.path(), cfg };
            fixture.add(0, block.cbor());
            fixture.save();
            scheduler sched { 4 };
            const chunk_registry source { dir.path(), chunk_registry_settings_t {
                .mode=chunk_registry::mode::store, .ccfg=cfg, .sched=sched
            } };
            ledger::state st { cfg, sched };
            bool reported = false;
            txwit::processor proc { source, st, [&](const std::string &message) {
                reported |= message.find("shelley vkey witness failed") != std::string::npos;
            } };
            expect(throws([&] { proc.apply({ &source.chunks().begin()->second }); }));
            expect(reported);
            expect_equal(st.end_offset(), uint64_t { 0 });
        };

        "Dijkstra proposals, votes and donations survive validation and ledger update collection"_test = [] {
            using namespace cardano;
            const configs_dir files { configs_dir::network_path("musashi") };
            const cardano::config cfg { files };
            scheduler sched { 4 };
            ledger::state st { cfg, sched };
            const auto initial_balance = st.utxo_balance();
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "dijkstra-governance" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vk = crypto::ed25519::extract_vk(sk);
            const auto key = crypto::blake2b::digest<key_hash>(vk);
            uint8_vector address { static_cast<uint8_t>(0x60 | cfg.shelley_network_id) };
            address << key;
            uint8_vector reward_address { static_cast<uint8_t>(0xE0 | cfg.shelley_network_id) };
            reward_address << key;
            constexpr uint64_t fee = 1'000'000, donation = 123, output = 5'000'000;
            cbor::encoder tx_body {};
            tx_body.map(6).uint(0).array(1).array(2).bytes(tx_hash {}).uint(0)
                .uint(1).array(1).array(2).bytes(address).uint(output)
                .uint(2).uint(fee)
                .uint(4).array(2).array(3).uint(7).array(2).uint(0).bytes(key).uint(st.params().key_deposit)
                .array(4).uint(16).array(2).uint(0).bytes(key).uint(st.params().drep_deposit).s_null()
                .uint(20).array(1).array(4).uint(st.params().gov_action_deposit).bytes(reward_address)
                .array(1).uint(6).array(2).text("https://example.com/proposal").bytes(datum_hash {})
                .uint(22).uint(donation);
            const auto tx_id = crypto::blake2b::digest<tx_hash>(tx_body.cbor());
            crypto::ed25519::signature sig {};
            crypto::ed25519::sign(sig, tx_id, sk);
            cbor::encoder vote_body {};
            vote_body.map(4).uint(0).array(1).array(2).bytes(tx_id).uint(0)
                .uint(1).array(1).array(2).bytes(address).uint(output - fee)
                .uint(2).uint(fee)
                .uint(19).map(1).array(2).uint(2).bytes(key)
                .map(1).array(2).bytes(tx_id).uint(0).array(2).uint(1).s_null();
            crypto::ed25519::signature vote_sig {};
            crypto::ed25519::sign(vote_sig, crypto::blake2b::digest<tx_hash>(vote_body.cbor()), sk);
            cbor::encoder body {};
            body.array(3).array(2).array(4).raw_cbor(tx_body.cbor())
                .map(1).uint(0).array(1).array(2).bytes(vk).bytes(sig)
                .s_null().boolean(true)
                .array(4).raw_cbor(vote_body.cbor())
                .map(1).uint(0).array(1).array(2).bytes(vk).bytes(vote_sig)
                .s_null().boolean(true).s_null().s_null();
            cbor::encoder block {};
            block.array(2).uint(8).array(2).array(2).array(10)
                .uint(0).uint(0).s_null().bytes(vkey {}).bytes(vrf_vkey {})
                .array(2).bytes(vrf_result {}).bytes(vrf_proof {}).uint(body.cbor().size())
                .bytes(crypto::blake2b::digest<block_hash>(body.cbor()))
                .array(4).bytes(kes_vkey {}).uint(0).uint(0).bytes(signature {})
                .array(2).uint(12).uint(0)
                .bytes(cardano_kes_signature_data {}).raw_cbor(body.cbor());
            const parsed_block parsed { block.cbor(), cfg };
            const file::tmp_directory dir { "dijkstra-governance" };
            std::vector<index::timed_update::item> timed;
            ledger::rules::transaction_pots pots;
            for (const auto *tx: parsed.blk->txs()) {
                pots.add(true, tx->fee(), tx->donation());
                index::timed_update::collect_ledger_updates(*tx, dynamic_cast<const conway::tx_base *>(tx),
                    { tx->block().slot(), tx->index(), 0 }, [&](const auto &loc, auto &&update, bool, bool) {
                        timed.emplace_back(loc, std::forward<decltype(update)>(update));
                    }, [](const auto &) {});
            }
            expect_equal(timed.size(), 6);
            expect(std::ranges::any_of(timed, [&](const auto &item) {
                const auto *proposal = std::get_if<proposal_t>(&item.update);
                if (!proposal)
                    return false;
                return std::ranges::equal(proposal->id.tx_id, tx_id)
                    && proposal->procedure.deposit == st.params().gov_action_deposit;
            }));
            expect(std::ranges::any_of(timed, [](const auto &item) {
                const auto *prelude = std::get_if<index::timed_update::conway_tx_prelude>(&item.update);
                return prelude && prelude->has_proposals;
            }));
            expect(std::ranges::any_of(timed, [&](const auto &item) {
                const auto *vote = std::get_if<conway::vote_info_t>(&item.update);
                if (!vote)
                    return false;
                return vote->action_id == gov_action_id_t { tx_id, 0 } && std::ranges::equal(vote->voter.hash, key);
            }));
            expect(std::ranges::any_of(timed, [&](const auto &item) {
                const auto *prelude = std::get_if<index::timed_update::conway_tx_prelude>(&item.update);
                return prelude && prelude->voting_dreps.contains(credential_t { key, false });
            }));
            expect_equal(pots.donations, donation);
            expect_equal(pots.fees, 2 * fee);

            storage::chunk_fixture_t fixture { dir.path(), cfg };
            fixture.add(0, block.cbor());
            fixture.save();
            const chunk_registry source { dir.path(), chunk_registry_settings_t {
                .mode=chunk_registry::mode::store, .ccfg=cfg, .sched=sched
            } };
            ledger::utxo_update_list initial(1);
            initial[0].try_emplace(tx_out_ref { {}, 0 }, tx_out_data { .address_raw=address,
                .coin=output + fee + donation + st.params().key_deposit
                    + st.params().drep_deposit + st.params().gov_action_deposit });
            (void)st.process_updates(cardano::ledger::update_scope_t::epoch, { .utxos=std::move(initial) });
            txwit::processor proc { source, st };
            proc.apply({ &source.chunks().begin()->second });
            expect_equal(st.end_offset(), block.cbor().size());
            expect_equal(st.utxo_balance(), initial_balance + output - fee);
            expect(st.has_stake(stake_ident { key, false }));
            expect(st.has_drep(credential_t { key, false }));

            ledger::state transaction_state { cfg, sched };
            ledger::utxo_update_list transaction_initial(1);
            transaction_initial[0].try_emplace(tx_out_ref { {}, 0 }, tx_out_data { .address_raw=address,
                .coin=output + fee + donation + transaction_state.params().key_deposit
                    + transaction_state.params().drep_deposit + transaction_state.params().gov_action_deposit });
            (void)transaction_state.process_updates(cardano::ledger::update_scope_t::epoch, { .utxos=std::move(transaction_initial) });
            const auto initial_checkpoint = (std::filesystem::path { dir.path() } / "transaction-initial.zpp").string();
            transaction_state.save_zpp(initial_checkpoint);
            txwit::processor transaction_processor { source, transaction_state };
            const auto apply_transactions = [&] {
                transaction_processor.apply_transactions(parsed.blk, 7);
            };
            apply_transactions();
            expect_equal(transaction_state.end_offset(), uint64_t { 0 });
            expect_equal(transaction_state.utxo_balance(), st.utxo_balance());
            expect(transaction_state.has_stake(stake_ident { key, false }));
            expect(transaction_state.has_drep(credential_t { key, false }));
            expect(transaction_state.pointers().contains(stake_pointer { 0, 7, 0 }));
            expect(!transaction_state.pointers().contains(stake_pointer { 0, 0, 0 }));
            const auto checkpoint = (std::filesystem::path { dir.path() } / "checkpoint.zpp").string();
            transaction_state.save_zpp(checkpoint);
            ledger::state saved { cfg, sched, ledger::state::init_mode::empty };
            saved.load_zpp(checkpoint);
            expect(saved == transaction_state);
            expect(throws(apply_transactions));
            transaction_state.load_zpp(initial_checkpoint);
            apply_transactions();
            expect(transaction_state == saved);
        };

        "body size limits exclude the header and require its declared size"_test = [] {
            struct test_case {
                unsigned limit;
                unsigned header_limit;
                unsigned declared;
                txwit::validation_mode mode;
                std::string_view failure;
            };
            for (const auto &[limit, header_limit, declared, mode, expected_failure]: {
                    test_case { 4, 65535, 4, txwit::validation_mode::block, {} },
                    test_case { 3, 65535, 4, txwit::validation_mode::block, "block body size of 4 exceeded the limit of 3" },
                    test_case { 4, 65535, 5, txwit::validation_mode::block, "has body size 4 but its header declares 5" },
                    test_case { 4, 0, 4, txwit::validation_mode::block, "block header size of" },
                    test_case { 0, 0, 4, txwit::validation_mode::transaction, {} },
                    test_case { 0, 0, 5, txwit::validation_mode::transaction, "has body size 4 but its header declares 5" }
                }) {
                auto genesis = json::load(install_path("etc/mainnet/shelley-genesis.json")).as_object();
                genesis.at("protocolParams").as_object().at("maxBlockBodySize") = limit;
                genesis.at("protocolParams").as_object().at("maxBlockHeaderSize") = header_limit;
                auto chain = sync::gen_chain({ .height=1,
                    .cfg={{"shelley-genesis", config_json{std::move(genesis)}}} });
                chain.cardano_cfg.set_shelley_start_epoch(0);
                if (declared != 4) {
                    auto parsed = cbor::zero2::parse(chain.data);
                    auto &envelope = parsed.get().array();
                    envelope.read(); // era
                    auto &fields = envelope.read().array().read().array().read().array();
                    for (size_t i = 0; i < 6; ++i)
                        fields.read();
                    const auto encoded = fields.read().data_raw();
                    expect(fatal(encoded.size() == 1 && encoded[0] == 4));
                    chain.data[encoded.data() - chain.data.data()] = static_cast<uint8_t>(declared);
                }
                const file::tmp_directory dir{"txwit-body-size"};
                storage::chunk_fixture_t fixture{dir.path(), chain.cardano_cfg};
                fixture.add(0, chain.data);
                fixture.save();
                scheduler sched{4};
                const chunk_registry source{dir.path(), chunk_registry_settings_t{
                    .mode=chunk_registry::mode::store, .ccfg=chain.cardano_cfg, .sched=sched
                }};
                cardano::ledger::state st{source.config(), sched};
                cardano::ledger::updates_t proposals{};
                for (const auto &[key, delegate]: source.config().shelley_delegates) {
                    auto &item = proposals.timed.emplace_back();
                    item.loc = { 1, 0, 0 };
                    item.update = cardano::param_update_proposal{ .key_id=key, .update={ .protocol_ver=cardano::protocol_version{8, 0} }, .epoch=0 };
                }
                (void)st.process_updates(cardano::ledger::update_scope_t::epoch, std::move(proposals));
                st.start_epoch(0);
                expect(fatal(st.params().max_block_body_size == limit));
                expect(fatal(st.params().max_block_header_size == header_limit));
                txwit::processor proc{source, st};
                storage::chunk_cptr_list chunks{&source.chunks().begin()->second};
                std::string failure;
                try {
                    if (mode == txwit::validation_mode::block)
                        proc.apply(chunks);
                    else
                        proc.apply(chunks, {}, {}, txwit::witness_type::all, {}, mode);
                } catch (const std::exception &ex) {
                    failure = ex.what();
                }
                if (expected_failure.empty()) {
                    expect(failure.empty()) << failure;
                    expect_equal(st.end_offset(), mode == txwit::validation_mode::block ? chain.data.size() : size_t { 0 });
                } else
                    expect(failure.find(expected_failure) != std::string::npos) << failure;
            }
        };

        "Babbage collateral returns can be spent later in the same block"_test = [] {
            cardano::config cfg { cardano::config::get() };
            cfg.set_shelley_start_epoch(0);
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "collateral-return" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vk = crypto::ed25519::extract_vk(sk);
            uint8_vector address { 0x61 };
            address << crypto::blake2b::digest<cardano::key_hash>(vk);
            cardano::block_producer block { sk, seed, cardano::vrf03_create_sk_from_seed(seed) };
            block.prev_hash = cfg.byron_genesis_hash;
            block.txs.push_back({ .outputs={{address, 1}}, .collateral={{{}, 0, sk, vk}},
                .collateral_return=cardano::block_producer::tx_output { address, 100 }, .invalid=true });
            const cardano::parsed_block first { block.cbor(), cfg };
            const cardano::tx_out_ref returned { first.blk->txs().front()->hash(), 1 };
            block.txs.push_back({ {{returned.hash, returned.idx, sk, vk}}, {{address, 100}} });
            const auto bytes = block.cbor();
            const cardano::parsed_block parsed { bytes, cfg };

            const file::tmp_directory dir { "same-block-collateral-return" };
            scheduler sched { 4 };
            storage::chunk_fixture_t fixture { dir.path(), cfg };
            fixture.add(0, bytes);
            fixture.save();
            const chunk_registry source { dir.path(), chunk_registry_settings_t {
                .mode=chunk_registry::mode::store, .ccfg=cfg, .sched=sched
            } };
            cardano::ledger::state st { source.config(), sched, cardano::ledger::state::init_mode::empty };
            cardano::ledger::updates_t proposals{};
            for (const auto &[key, delegate]: cfg.shelley_delegates) {
                auto &item = proposals.timed.emplace_back();
                item.loc = { 1, 0, 0 };
                item.update = cardano::param_update_proposal{ .key_id=key, .update={ .min_fee_a=0, .min_fee_b=0, .protocol_ver=cardano::protocol_version{ 8, 0 } }, .epoch=0 };
            }
            (void)st.process_updates(cardano::ledger::update_scope_t::epoch, std::move(proposals));
            st.start_epoch(0);
            cardano::ledger::utxo_update_list initial(1);
            initial[0].try_emplace(cardano::tx_out_ref { {}, 0 }, cardano::tx_out_data { .address_raw=address, .coin=150 });
            (void)st.process_updates(cardano::ledger::update_scope_t::epoch, { .utxos=std::move(initial) });
            txwit::processor proc { source, st };
            proc.apply({ &source.chunks().begin()->second }, {}, {}, txwit::witness_type::none);
            expect_equal(st.end_offset(), bytes.size());
            expect_equal(st.utxos().size(), 1);
            expect(!st.utxos().contains(returned));
            expect(st.utxos().contains(cardano::tx_out_ref { parsed.blk->txs().back()->hash(), 0 }));
        };

        "a later batch can spend a provisional output until a deferred witness fails"_test = [] {
            using namespace cardano;
            cardano::config cfg{ cardano::config::get() };
            cfg.set_shelley_start_epoch(0);
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view{ "provisional" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto vk = crypto::ed25519::extract_vk(sk);
            const auto wrong = crypto::ed25519::create_sk_from_seed(
                crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view{ "wrong" }));
            uint8_vector address{ 0x61 };
            address << crypto::blake2b::digest<key_hash>(vk);
            enum class failure { none, signature, plutus, compressed_plutus };
            struct test_case { failure fail; size_t first_chunk_blocks = 1; size_t workers = 4; };
            constexpr test_case cases[] = {
                { failure::none }, { failure::none, 3, 1 }, { failure::none, 3, 2 }, { failure::none, 3 },
                { failure::signature }, { failure::plutus }, { failure::compressed_plutus }, { failure::compressed_plutus, 3 }
            };
            for (const auto &[fail, first_chunk_blocks, workers]: cases) {
                const bool script = fail == failure::plutus || fail == failure::compressed_plutus;
                block_producer block{ sk, seed, vrf03_create_sk_from_seed(seed) };
                block.prev_hash = cfg.byron_genesis_hash;
                tx_out_data funding{ .address_raw=address, .coin=100 };
                uint8_vector first;
                if (script) {
                    funding.script_ref.emplace(script_type::plutus_v2, uint8_vector::from_hex("450100002499"));
                    funding.address_raw = uint8_vector{ 0x71 };
                    funding.address_raw << funding.script_ref->hash();
                    funding.datum = datum_option_t{ uint8_vector{ 0 } };
                    cbor::encoder body{}, header{};
                    body.array(1).map(3).uint(0).array(1).array(2).bytes(tx_hash{}).uint(0)
                        .uint(1).array(1).array(2).bytes(address).uint(100).uint(2).uint(0)
                        .array(1).map(1).uint(5).array(1).array(4).uint(0).uint(0).uint(0)
                        .array(2).uint(0).uint(0).map(0).array(0);
                    header.array(2).uint(6).array(5).array(2).array(10)
                        .uint(0).uint(0).bytes(block.prev_hash).bytes(vkey{}).bytes(vrf_vkey{})
                        .array(2).bytes(vrf_result{}).bytes(vrf_proof{}).uint(body.cbor().size()).bytes(block_hash{})
                        .array(4).bytes(kes_vkey{}).uint(0).uint(0).bytes(signature{})
                        .array(2).uint(8).uint(0).bytes(cardano_kes_signature_data{}).raw_cbor(body.cbor());
                    first = std::move(header.cbor());
                } else {
                    block.txs.push_back({ { { {}, 0, fail == failure::signature ? wrong : sk, vk } }, { { address, 100 } } });
                    first = block.cbor();
                }
                const file::tmp_directory dir{ "late-witness" };
                storage::chunk_fixture_t fixture{ dir.path(), cfg };
                const parsed_block parsed{ first, cfg };
                block.prev_hash = parsed.blk->hash();
                tx_out_ref output{ parsed.blk->txs().front()->hash(), 0 };
                size_t end = first.size();
                const auto count = fail == failure::signature ? validator::undo_history_t::max_inflight_epochs : first_chunk_blocks + 1;
                uint8_vector chunk_bytes = first;
                for (size_t i = 1; i < count; ++i) {
                    if (i >= first_chunk_blocks) {
                        fixture.add(end - chunk_bytes.size(), chunk_bytes);
                        chunk_bytes.clear();
                    }
                    block.slot = fail == failure::signature ? i * cfg.shelley_epoch_length : 2 * i;
                    block.height = i;
                    block.txs.clear();
                    block.txs.push_back({ { { output.hash, 0, sk, vk } }, { { address, 100 } } });
                    const auto bytes = block.cbor();
                    chunk_bytes << bytes;
                    end += bytes.size();
                    const parsed_block next{ bytes, cfg };
                    block.prev_hash = next.blk->hash();
                    output.hash = next.blk->txs().front()->hash();
                }
                fixture.add(end - chunk_bytes.size(), chunk_bytes);
                fixture.save();
                scheduler sched{ workers };
                const chunk_registry source{ dir.path(), chunk_registry_settings_t {
                    .mode=chunk_registry::mode::store, .ccfg=cfg, .sched=sched
                } };
                ledger::state st{ source.config(), sched, ledger::state::init_mode::empty };
                ledger::updates_t proposals{};
                for (const auto &[key, delegate]: cfg.shelley_delegates) {
                    auto &item = proposals.timed.emplace_back();
                    item.loc = { 1, 0, 0 };
                    item.update = param_update_proposal{ .key_id=key, .update={ .min_fee_a=0, .min_fee_b=0,
                        .protocol_ver=protocol_version{ 8, 0 } }, .epoch=0 };
                }
                (void)st.process_updates(ledger::update_scope_t::epoch, std::move(proposals));
                st.start_epoch(0);
                ledger::utxo_update_list initial(1);
                const tx_out_ref original{ {}, 0 };
                initial.front().try_emplace(original, std::move(funding));
                (void)st.process_updates(ledger::update_scope_t::epoch, { .utxos=std::move(initial) });

                std::promise<void> release, started;
                auto running = started.get_future();
                const auto expected = script ? "redeemer " : "shelley vkey witness failed";
                txwit::processor proc{ source, st, [expected, &started, ready=release.get_future().share()](const std::string &message) {
                    if (message.find(expected) != std::string::npos) {
                        started.set_value();
                        (void)ready.wait_for(std::chrono::seconds{ 10 });
                    }
                    throw error(message);
                } };
                validator::undo_segment_t segment{ 0, end, count };
                proc.on_undo([&](auto &&record) { segment.records.emplace_back(std::move(record)); });
                validator::validation_group checks{ source.validation_tasks() };
                std::atomic_bool published = false;
                storage::chunk_cptr_list chunks;
                for (const auto &[offset, chunk]: source.chunks())
                    chunks.push_back(&chunk);
                if (first_chunk_blocks > 1 && fail == failure::none) {
                    auto malformed = *chunks.front();
                    ++malformed.blocks.at(1).offset;
                    txwit::processor invalid{ source, st };
                    expect(throws([&] { invalid.apply({ &malformed, chunks.back() }); }));
                    expect_equal(st.end_offset(), 0U);
                    expect(st.utxos().contains(original));
                }
                if (fail == failure::plutus) {
                    for (const auto *chunk: chunks)
                        proc.apply_incremental({ chunk }, checks, {});
                } else {
                    proc.apply_incremental(std::move(chunks), checks, [&] {
                        if (fail == failure::signature)
                            expect(running.wait_for(std::chrono::seconds{ 5 }) == std::future_status::ready);
                    });
                }
                checks.seal([&] { published = true; });
                expect_equal(st.end_offset(), segment.end);
                expect(st.utxos().contains(output));
                if (first_chunk_blocks > 1)
                    expect_equal(segment.records.size(), 2U);
                if (fail == failure::signature)
                    expect_equal(st.epoch(), count - 1);
                if (fail != failure::none) {
                    expect(running.wait_for(std::chrono::seconds{ 5 }) == std::future_status::ready);
                    expect(!published.load());
                }
                release.set_value();
                expect(sched.process_ok(false) == (fail == failure::none));
                expect(published.load() == (fail == failure::none));
                if (fail != failure::none) {
                    expect_equal(source.validation_tasks().limit(), 0U);
                    try {
                        source.validation_tasks().check(0);
                    } catch (const std::exception &ex) {
                        expect(std::string_view{ ex.what() }.contains(expected)) << ex.what();
                    }
                    segment.revert(st);
                    expect_equal(st.epoch(), 0U);
                    expect_equal(st.utxos().size(), 1U);
                    expect(st.utxos().contains(original));
                }
            }
        };

        "direct and queued batches reject invalid signatures before ledger application"_test = [] {
            const auto seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "signature-worker" });
            const auto sk = crypto::ed25519::create_sk_from_seed(seed);
            const auto other_seed = crypto::blake2b::digest<crypto::ed25519::seed>(std::string_view { "wrong-key" });
            const auto wrong_vk = crypto::ed25519::extract_vk(crypto::ed25519::create_sk_from_seed(other_seed));
            for (const size_t num_chunks: { 1, 2 }) {
                const file::tmp_directory dir { "txwit-parallel-signatures" };
                storage::chunk_fixture_t fixture { dir.path() };
                cardano::block_producer block { sk, seed, cardano::vrf03_create_sk_from_seed(seed) };
                block.prev_hash = cardano::config::get().byron_genesis_hash;
                // The signature is made with sk but advertises another key.
                block.txs.push_back({ { { {}, 0, sk, wrong_vk } }, {} });
                size_t offset = 0;
                for (size_t i = 0; i < num_chunks; ++i) {
                    uint8_vector chunk_bytes;
                    for (size_t j = 0; j < 8; ++j) {
                        block.height = i * 8 + j;
                        block.slot = block.height * 2;
                        block.txs.front().inputs.front().txo_idx = cardano::tx_out_idx { block.height };
                        const auto bytes = block.cbor();
                        cbor::zero2::decoder dec { bytes };
                        const cardano::block_container parsed { offset + chunk_bytes.size(), dec.read() };
                        block.prev_hash = parsed->hash();
                        chunk_bytes << bytes;
                    }
                    expect(fatal(chunk_bytes.size() < (1U << 20)));
                    fixture.add(offset, chunk_bytes);
                    offset += chunk_bytes.size();
                }
                fixture.save();
                scheduler sched { 4 };
                const chunk_registry source { dir.path(), chunk_registry_settings_t {
                    .mode=chunk_registry::mode::store, .sched=sched
                } };
                storage::chunk_cptr_list chunks;
                for (const auto &[id, chunk]: source.chunks())
                    chunks.push_back(&chunk);
                cardano::ledger::state st { source.config(), sched };
                st.start_epoch(0);
                std::atomic_size_t signature_errors { 0 };
                txwit::processor proc { source, st, [&](const auto &message) {
                    if (message.find("shelley vkey witness failed") != std::string::npos)
                        ++signature_errors;
                    throw error(message);
                } };
                // One small chunk uses the direct path; two use compressed,
                // queued batches whose raw block views outlive preparation.
                expect(throws([&] { proc.apply(chunks); }));
                expect(signature_errors.load() > 0);
                expect_equal(st.end_offset(), 0);
                expect_equal(proc.end_offset(), 0);
                expect(!sched.process_ok(false));
            }
        };

        "epoch setup precedes ledger application"_test = [&] {
            cardano::ledger::state st { cr.config(), cr.sched() };
            txwit::processor proc { cr, st };
            storage::chunk_cptr_list chunks;
            for (const auto &[id, chunk]: cr.chunks()) {
                if (chunk.offset >= target->end_offset)
                    break;
                chunks.push_back(&chunk);
            }
            size_t setup_calls = 0;
            proc.apply({}, {}, target, txwit::witness_type::all, [&] { ++setup_calls; });
            expect_equal(setup_calls, 1);
            expect_equal(st.end_offset(), 0);
            expect(throws([&] {
                proc.apply(chunks, {}, target, txwit::witness_type::all, [&] {
                    throw error("epoch setup failed");
                });
            }));
            expect_equal(st.end_offset(), 0);
            proc.apply(chunks, {}, target, txwit::witness_type::all, [&] {
                ++setup_calls;
                expect_equal(st.end_offset(), 0);
                st.start_epoch(0);
            });
            expect_equal(setup_calls, 2);
            expect_equal(proc.end_offset(), target->end_offset);
            expect_equal(st.end_offset(), target->end_offset);

            storage::chunk_list unsplit;
            for (const auto *chunk: chunks)
                unsplit.emplace_back(chunk->without_blocks());
            chunks.clear();
            for (const auto &chunk: unsplit)
                chunks.emplace_back(&chunk);
            cardano::ledger::state baseline{ cr.config(), cr.sched() };
            txwit::processor serial{ cr, baseline };
            serial.apply(chunks, {}, target, txwit::witness_type::all, [&] { baseline.start_epoch(0); });
            expect(st == baseline);
        };
    };
};
