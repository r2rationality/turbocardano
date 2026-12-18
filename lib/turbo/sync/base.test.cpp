/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/test.hpp>
#include <turbo/sync/mocks.hpp>
#include <turbo/validator.hpp>
#include "base.hpp"

namespace {
    using namespace turbo;
    using namespace turbo::sync;

    struct test_peer_info: peer_info {
        explicit test_peer_info(const cardano::point &tip_)
            : _tip { static_cast<cardano::point3>(tip_) }
        {
        }

        std::string id() const override
        {
            return "test-peer";
        }

        const cardano::optional_point3 &tip() const override
        {
            return _tip;
        }

        const cardano::optional_point &intersection() const override
        {
            return _intersection;
        }

        void intersection(const cardano::optional_point &new_intersection) override
        {
            _intersection = new_intersection;
        }
    private:
        cardano::optional_point3 _tip {};
        cardano::optional_point _intersection {};
    };

    struct partial_progress_syncer: syncer {
        std::exception_ptr failure = std::make_exception_ptr(cardano::network::transient_error{"recoverable failure after progress"});

        partial_progress_syncer(chunk_registry &cr, uint8_vector first_chunk, uint8_vector second_chunk, std::string obsolete_path,
            std::function<void()> on_retry={}, bool fail_after_progress=true)
            : syncer { cr }, _first_chunk { std::move(first_chunk) }, _second_chunk { std::move(second_chunk) },
                _obsolete_path { std::move(obsolete_path) }, _on_retry { std::move(on_retry) }, _fail_after_progress { fail_after_progress }
        {
        }

    private:
        uint8_vector _first_chunk {};
        uint8_vector _second_chunk {};
        std::string _obsolete_path {};
        std::function<void()> _on_retry {};
        bool _fail_after_progress;

        void wait_before_retry(std::chrono::milliseconds) override
        {
        }

        bool sync_attempt(peer_info &peer, cardano::optional_slot) override
        {
            if (peer.intersection()) {
                if (_on_retry)
                    _on_retry();
                local_chain().add_buffer(local_chain().num_bytes(), std::move(_second_chunk));
                return false;
            }
            local_chain().add_buffer(0, std::move(_first_chunk));
            local_chain().remover().mark(_obsolete_path, std::chrono::seconds { -1 });
            if (_fail_after_progress)
                std::rethrow_exception(failure);
            return false;
        }
    };
}

suite turbo_sync_base_suite = [] {
    "turbo::sync::base"_test = [] {
        optional_progress_point target{};
        expect_equal(false, optional_point{} < target);
        expect_equal(false, optional_point{point{{}, 0U}} < target);
        "partial sync saves only at completion"_test = [] {
            for (const bool fail_after_progress: { false, true }) {
                const file::tmp_directory dir { "sync-final-snapshot" };
                const auto chain = gen_chain({ .height=3 });
                file_remover remover;
                chunk_registry cr { dir.path(), chunk_registry_settings_t { .ccfg=chain.cardano_cfg, .fr=remover } };
                const auto split = chain.blocks.front()->blk.raw().size();
                uint8_vector first { static_cast<buffer>(chain.data).subbuf(0, split) };
                uint8_vector second { static_cast<buffer>(chain.data).subbuf(split) };
                const auto obsolete_path = dir.path() + "/obsolete";
                file::write(obsolete_path, std::string_view { "obsolete" });
                bool retried = false;
                partial_progress_syncer syncer { cr, std::move(first), std::move(second), obsolete_path, [&] {
                    retried = true;
                    expect(cr.validator().snapshots().empty());
                }, fail_after_progress };
                auto peer = std::make_shared<test_peer_info>(*chain.tip);
                expect(syncer.sync(peer));
                expect(retried);
                expect_equal(cr.validator().snapshots().size(), 1);
                expect_equal(cr.validator().snapshots().rbegin()->end_offset, cr.num_bytes());
            }
        };
        "a rejected replacement keeps its peer intersection and consumes a retry"_test = [] {
            const file::tmp_directory dir{ "sync-rejected-replacement" };
            const auto chain = gen_chain({ .height=3 });
            chunk_registry cr{ dir.path(), chunk_registry_settings_t{ .ccfg=chain.cardano_cfg } };
            cr.accept_anything_or_throw({}, *chain.tip, [&] { cr.add_buffer(0, chain.data); });
            const auto selected = cr.tip();
            const optional_point intersection{ cr.find_block_by_offset(0).point() };
            auto peer = std::make_shared<test_peer_info>(*chain.tip);
            peer->intersection(intersection);
            size_t attempts = 0;
            partial_progress_syncer syncer{ cr, {}, {}, {}, [&] {
                expect_equal(peer->intersection(), intersection);
                if (++attempts > 3)
                    throw std::logic_error{ "unexpected extra retry" };
                throw cardano::network::transient_error{ "interrupted replacement" };
            } };
            expect(throws<cardano::network::transient_error>([&] { syncer.sync(peer); }));
            expect_equal(attempts, 3U);
            expect_equal(peer->intersection(), intersection);
            expect_equal(cr.tip(), selected);
            expect(fatal(!cr.validator().snapshots().empty()));
            expect_equal(cr.validator().snapshots().back().end_offset, selected->end_offset);
        };
        "terminal sync failures preserve the error and checkpoint accepted progress when possible"_test = [] {
            enum class fault { action, commit, snapshot };
            for (const auto fail: { fault::action, fault::commit, fault::snapshot }) {
                const file::tmp_directory dir { "sync-permanent-failure" };
                const auto chain = gen_chain({ .height=3 });
                file_remover remover;
                chunk_registry cr { dir.path(), chunk_registry_settings_t {
                    .ccfg=chain.cardano_cfg, .fr=remover } };
                const auto first = chain.blocks.front()->blk.raw();
                const auto obsolete = dir.path() + "/obsolete";
                file::write(obsolete, std::string_view{"obsolete"});
                size_t retries = 0;
                partial_progress_syncer syncer { cr, uint8_vector{first}, {}, obsolete, [&] { ++retries; } };
                if (fail == fault::commit)
                    cr.before_commit([] { throw std::logic_error{"commit failed"}; });
                else
                    syncer.failure = std::make_exception_ptr(std::logic_error{"action failed"});
                if (fail == fault::snapshot)
                    std::filesystem::create_directory(dir.path() + "/validate/state.json.tmp");
                auto peer = std::make_shared<test_peer_info>(*chain.tip);
                expect(throws<std::logic_error>([&] { syncer.sync(peer); }));
                expect_equal(retries, 0);
                expect_equal(cr.valid_end_offset(), fail == fault::commit ? 0 : first.size());
                expect(!cr.tx());
                const auto snapshots = cr.validator().snapshots();
                expect(fatal(snapshots.size() == (fail == fault::action ? 1U : 0U)));
                if (fail == fault::action)
                    expect_equal(snapshots.front().end_offset, first.size());
            }
        };
        "exhausted network retries checkpoint the last accepted progress"_test = [] {
            const file::tmp_directory dir{ "sync-retry-snapshot" };
            const auto chain = gen_chain({ .height=3 });
            chunk_registry cr{ dir.path(), chunk_registry_settings_t{ .ccfg=chain.cardano_cfg } };
            const auto first = chain.blocks.front()->blk.raw();
            const auto obsolete = dir.path() + "/obsolete";
            file::write(obsolete, std::string_view{ "obsolete" });
            partial_progress_syncer syncer{ cr, uint8_vector{ first }, {}, obsolete, [&] {
                expect(cr.validator().snapshots().empty());
                throw cardano::network::transient_error{ "peer unavailable" };
            } };
            auto peer = std::make_shared<test_peer_info>(*chain.tip);
            expect(throws<cardano::network::transient_error>([&] { syncer.sync(peer); }));
            const auto snapshots = cr.validator().snapshots();
            expect(fatal(snapshots.size() == 1));
            expect_equal(snapshots.front().end_offset, first.size());
        };
        "cleanup after recoverable progress"_test = [] {
            const auto directory = test_directory("test-sync-base-cleanup");
            const auto &data_dir = directory.path();
            const auto chain = gen_chain();
            file_remover remover {};
            chunk_registry cr { data_dir, chunk_registry_settings_t { .ccfg=chain.cardano_cfg, .fr=remover } };
            const auto obsolete_path = fmt::format("{}/obsolete-ledger.bin", data_dir);
            file::write(obsolete_path, std::string_view { "obsolete" });
            uint8_vector first_chunk {}, second_chunk {};
            for (size_t i = 0; i < chain.blocks.size(); ++i) {
                if (i < chain.blocks.size() / 2)
                    first_chunk << *chain.blocks.at(i)->data;
                else
                    second_chunk << *chain.blocks.at(i)->data;
            }
            auto peer = std::make_shared<test_peer_info>(*chain.tip);
            partial_progress_syncer syncer { cr, std::move(first_chunk), std::move(second_chunk), obsolete_path };

            expect(syncer.sync(peer));
            expect(!std::filesystem::exists(obsolete_path));
        };
    };
};
