/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/network/mock.hpp>
#include <turbo/cbor/zero2.hpp>
#include <turbo/chunk-registry.hpp>
#include <turbo/common/test.hpp>
#include <turbo/common/variant.hpp>
#include <turbo/common/zstd.hpp>
#include <turbo/sync/mocks.hpp>
#include <turbo/storage/test.hpp>
#include "handler.hpp"
#include "messages.hpp"

namespace {
    namespace dt = turbo;
    using namespace turbo;
    using namespace turbo::cardano;
    using namespace turbo::cardano::network;
    using namespace turbo::cardano::network::miniprotocol;
    using namespace turbo::cardano::network::miniprotocol::blockfetch;

    template<typename T>
    uint8_vector encode(const T &val)
    {
        cbor::encoder enc {};
        val.to_cbor(enc);
        return std::move(enc.cbor());
    }

    msg_t decode(const buffer bytes)
    {
        auto pv = cbor::zero2::parse(bytes);
        return msg_t::from_cbor(pv.get());
    }
}

suite cardano_network_miniprotocol_blockfetch_suite = [] {
    "cardano::network::miniprotocol::blockfetch"_test = [] {
        const auto cr = std::make_shared<chunk_registry>(turbo::storage::sample_registry_path(), chunk_registry_settings_t { .mode=chunk_registry::mode::store });

        "compressed encoding metadata"_test = [] {
            using compressed_msg = msg_compressed_blocks_t;
            expect_equal(compressed_msg::encoding_zstd_fast,
                compressed_msg::encoding_for_compression_level(0));
            expect_equal(compressed_msg::encoding_zstd_fast,
                compressed_msg::encoding_for_compression_level(20));
            expect_equal(compressed_msg::encoding_zstd_max,
                compressed_msg::encoding_for_compression_level(21));
            expect_equal(compressed_msg::encoding_zstd_max,
                compressed_msg::encoding_for_compression_level(zstd::default_compression_level));

            const uint8_vector raw { 0, 1, 2, 3, 4, 5 };
            const compressed_msg fast {
                compressed_msg::encoding_zstd_fast,
                zstd::compress(raw, compressed_msg::fast_compression_level)
            };
            expect_equal(compressed_msg::fast_compression_level, fast.compression_level());
            expect_equal(raw, fast.bytes());

            const compressed_msg maximum {
                compressed_msg::encoding_zstd_max,
                zstd::compress(raw, zstd::default_compression_level)
            };
            expect_equal(zstd::default_compression_level, maximum.compression_level());
            expect_equal(raw, maximum.bytes());

            const auto decoded = decode(encode(maximum));
            expect(fatal(std::holds_alternative<compressed_msg>(decoded)));
            const auto &decoded_maximum = dt::variant::get_nice<compressed_msg>(decoded);
            expect_equal(compressed_msg::encoding_zstd_max, decoded_maximum.encoding);
            expect_equal(maximum.payload, decoded_maximum.payload);
            expect_equal(zstd::default_compression_level, decoded_maximum.compression_level());
        };

        "stream remains readable through rollback"_test = [] {
            const auto chain = sync::gen_chain({ .height=2 });
            for (const bool compressed: { false, true }) {
                const file::tmp_directory dir { "blockfetch-live" };
                file_remover remover;
                auto live = std::make_shared<chunk_registry>(dir.path(), chunk_registry_settings_t { .ccfg=cardano::config { chain.cfg }, .fr=remover });
                live->accept_anything_or_throw({}, *chain.tip, [&] { live->add_buffer(0, chain.data); });
                const auto first = live->chunks().begin()->second.blocks.front().point2();
                const auto last = static_cast<point2>(*live->tip());
                const auto path = live->full_path(live->chunks().begin()->second.rel_path());
                auto source = std::make_shared<chain_source>(live);
                handler h { source, config_t { .block_compression=compressed } };
                std::optional<data_generator_t> pending;
                h.data(encode(msg_request_range_t { first, last }), [&](data_generator_t &&gen) {
                    pending.emplace(std::move(gen));
                });
                expect(fatal(pending && pending->resume()));
                expect(std::holds_alternative<msg_start_batch_t>(decode(pending->result())));
                live->truncate({});
                source->publish({});
                remover.remove();
                expect(std::filesystem::exists(path));
                uint8_vector received;
                bool done = false;
                while (pending->resume()) {
                    auto msg = decode(pending->result());
                    if (const auto *b = std::get_if<msg_block_t>(&msg)) received << b->bytes;
                    else if (const auto *c = std::get_if<msg_compressed_blocks_t>(&msg)) received << c->bytes();
                    else done = std::holds_alternative<msg_batch_done_t>(msg);
                }
                expect(done);
                expect_equal(received, chain.data);
                pending.reset();
                remover.remove();
                expect(!std::filesystem::exists(path));
                mock_response_processor_t<msg_t> resp { decode };
                h.data(encode(msg_request_range_t { first, last }), std::ref(resp));
                expect(std::holds_alternative<msg_no_blocks_t>(resp.at(0)));
            }
        };

        "publication waits for commit and can advance beyond the checkpoint"_test = [] {
            const auto chain = sync::gen_chain({ .height=2 });
            const file::tmp_directory dir { "blockfetch-validated" };
            const auto first = chain.blocks.front()->blk.raw();
            {
                auto live = std::make_shared<chunk_registry>(dir.path(), chunk_registry_settings_t { .ccfg=chain.cardano_cfg });
                live->accept_anything_or_throw({}, *chain.tip, [&] { live->add_buffer(0, uint8_vector { first }); });
                live->save_state();
                chain_source source { live };
                const auto previous = source.current();
                live->before_commit([&] {
                    expect(throws([&] { source.publish({}); }));
                    expect(source.current() == previous);
                });
                live->accept_anything_or_throw(live->tip(), *chain.tip, [&] {
                    live->add_buffer(first.size(), uint8_vector { chain.blocks.back()->blk.raw() });
                });
                live->before_commit({});
                source.publish(previous->tip);
                expect_equal(source.current()->tip, chain.tip);
                expect_equal(live->validator().snapshots().back().end_offset, first.size());
            }
            auto stored = std::make_shared<chunk_registry>(dir.path(), chunk_registry_settings_t {
                .mode=chunk_registry::mode::store, .ccfg=chain.cardano_cfg });
            const chain_source source { stored };
            expect_equal(source.current()->tip, chain.tip);
            expect_equal(source.current()->chunks.size(), 2U);
        };

        "live publication repacks the fourth fragment while preserving a retained view"_test = [] {
            const auto chain = sync::gen_chain({ .height=4 });
            const file::tmp_directory dir { "blockfetch-live-repack" };
            file_remover remover;
            auto live = std::make_shared<chunk_registry>(dir.path(), chunk_registry_settings_t {
                .continuous=true, .ccfg=chain.cardano_cfg, .fr=remover });
            auto source = std::make_shared<chain_source>(live);
            for (size_t i = 0; i < 3; ++i) {
                const auto &block = chain.blocks[i]->blk;
                live->accept_anything_or_throw(live->tip(), progress_point { block->slot() }, [&] {
                    live->add_buffer(live->num_bytes(), uint8_vector { block.raw() }, 3);
                });
                source->publish({});
            }
            expect_equal(source->current()->chunks.size(), 3);
            auto retained = source->current();
            const auto old_path = retained->chunks.front()->path;
            const auto &fourth = chain.blocks.back()->blk;
            live->accept_anything_or_throw(live->tip(), progress_point { fourth->slot() }, [&] {
                live->add_buffer(live->num_bytes(), uint8_vector { fourth.raw() }, 3);
            });
            source->publish(retained->tip);
            expect_equal(source->current()->chunks.size(), 1);
            expect_equal(source->current()->chunks.front()->info.num_blocks, 4);
            remover.remove();
            expect(std::filesystem::exists(old_path));
            uint8_vector received;
            for (const auto &chunk: retained->chunks)
                received << zstd::read(chunk->path);
            const buffer expected = static_cast<buffer>(chain.data).subbuf(0, retained->tip->end_offset);
            expect_equal(static_cast<buffer>(received), expected);
            retained.reset();
            remover.remove();
            expect(!std::filesystem::exists(old_path));
        };

        "client done"_test = [&] {
            handler h { cr, config_t {} };
            mock_response_processor_t<msg_t> resp { decode };
            h.data(encode(msg_client_done_t {}), std::ref(resp));
            expect_equal(0, resp.size());
            expect(throws([&] { h.data(encode(msg_client_done_t {}), std::ref(resp)); }));
        };

        "request_range"_test = [&] {
            handler h { cr, config_t {} };
            mock_response_processor_t<msg_t> resp { decode };
            h.data(encode(msg_request_range_t {
                { 21598, block_hash::from_hex("02517B67DAB9416B39E333869B80E8425FE92665FCB0B2B5EE2B4C41D33901AB") },
                { 21599, block_hash::from_hex("3BD04916B6BC2AD849D519CFAE4FFE3B1A1660C098DBCD3E884073DD54BC8911") }
            }), std::ref(resp));
            expect_equal(4, resp.size());
            expect(std::holds_alternative<msg_start_batch_t>(resp.at(0)));
            expect(fatal(std::holds_alternative<msg_block_t>(resp.at(1))));
            //const auto &blk1 = dt::variant::get_nice<msg_block_t>(responses.at(1));
            auto pv1 = cbor::zero2::parse(dt::variant::get_nice<msg_block_t>(resp.at(1)).bytes);
            const block_container blk1 { 0, pv1.get() };
            expect_equal(21598, blk1->slot());
            expect(fatal(std::holds_alternative<msg_block_t>(resp.at(2))));
            auto pv2 = cbor::zero2::parse(dt::variant::get_nice<msg_block_t>(resp.at(2)).bytes);
            const block_container blk2 { 0, pv2.get() };
            expect_equal(21599, blk2->slot());
            expect(std::holds_alternative<msg_batch_done_t>(resp.at(3)));
        };

        "request_range compressed"_test = [&] {
            handler h { cr, config_t { .block_compression=true} };
            mock_response_processor_t<msg_t> resp { decode };
            h.data(encode(msg_request_range_t {
                { 21598, block_hash::from_hex("02517B67DAB9416B39E333869B80E8425FE92665FCB0B2B5EE2B4C41D33901AB") },
                { 21599, block_hash::from_hex("3BD04916B6BC2AD849D519CFAE4FFE3B1A1660C098DBCD3E884073DD54BC8911") }
            }), std::ref(resp));
            expect_equal(3, resp.size());
            expect(std::holds_alternative<msg_start_batch_t>(resp.at(0)));
            expect(std::holds_alternative<msg_compressed_blocks_t>(resp.at(1)));
            expect(std::holds_alternative<msg_batch_done_t>(resp.at(2)));
            const auto &blks = dt::variant::get_nice<msg_compressed_blocks_t>(resp.at(1));
            expect_equal(msg_compressed_blocks_t::encoding_zstd_fast, blks.encoding);
            expect_equal(msg_compressed_blocks_t::fast_compression_level, blks.compression_level());
            const auto bytes = blks.bytes();
            cbor::zero2::decoder dec { bytes };
            std::vector<std::unique_ptr<block_container>> blocks {};
            while (!dec.done()) {
                blocks.emplace_back(std::make_unique<block_container>(0, dec.read()));
            }
            expect_equal(2, blocks.size());
            expect_equal(21598, (*blocks.at(0))->slot());
            expect_equal(21599, (*blocks.at(1))->slot());
        };

        "bad request_range start"_test = [&] {
            handler h { cr, config_t {} };
            mock_response_processor_t<msg_t> resp { decode };
            h.data(encode(msg_request_range_t {
                { 21598, block_hash::from_hex("02517B67DAB9416B39E333869B80E8425FE92665FCB0B2B5EE2B4C41D33901AC") },
                { 21599, block_hash::from_hex("3BD04916B6BC2AD849D519CFAE4FFE3B1A1660C098DBCD3E884073DD54BC8911") }
            }), std::ref(resp));
            expect(fatal(resp.size() == 1));
            expect(std::holds_alternative<msg_no_blocks_t>(resp.at(0)));
        };

        "bad request_range end"_test = [&] {
            handler h { cr, config_t {} };
            mock_response_processor_t<msg_t> resp { decode };
            h.data(encode(msg_request_range_t {
                { 21598, block_hash::from_hex("02517B67DAB9416B39E333869B80E8425FE92665FCB0B2B5EE2B4C41D33901AB") },
                { 21599, block_hash::from_hex("3BD04916B6BC2AD849D519CFAE4FFE3B1A1660C098DBCD3E884073DD54BC8912") }
            }), std::ref(resp));
            expect(fatal(resp.size() == 1));
            expect(std::holds_alternative<msg_no_blocks_t>(resp.at(0)));
        };

        "wrong_message"_test = [&] {
            handler h { cr, config_t {} };
            mock_response_processor_t<msg_t> resp { decode };
            expect(throws([&]{ h.data(encode(msg_start_batch_t {}), std::ref(resp)); }));
        };

        "stopped"_test = [&] {
            handler h { cr, config_t {} };
            h.stopped();
            mock_response_processor_t<msg_t> resp { decode };
            expect(throws([&]{ h.data(encode(msg_client_done_t {}), std::ref(resp)); }));
        };

        "failed"_test = [&] {
            handler h { cr, config_t {} };
            h.failed("some error");
            mock_response_processor_t<msg_t> resp { decode };
            expect(throws([&]{ h.data(encode(msg_client_done_t {}), std::ref(resp)); }));
        };
    };
};
