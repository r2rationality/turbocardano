/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <thread>
#include <turbo/sync/base.hpp>

namespace turbo::sync {
    struct syncer::impl {
        impl(syncer &parent, chunk_registry &cr, cardano::network::peer_selection &ps)
            : _parent { parent }, _cr { cr }, _ps { ps }
        {
            _cr.register_processor(_proc);
        }

        ~impl()
        {
            _cr.remove_processor(_proc);
        }

        bool sync(peer_info &peer, cardano::optional_slot max_slot)
        {
            logger::info("attempting to sync with {} with the tip {}", peer.id(), peer.tip());
            // An empty upstream must not cause a local rollback.
            if (!peer.tip()) {
                _cr.save_state();
                return false;
            }
            const auto start_tip = _cr.tip();
            static constexpr size_t max_retries = 3;
            static constexpr size_t repack_fragment_threshold = 128;
            const auto peer_tip = cardano::point::from_point3(static_cast<cardano::point3>(peer.tip()));
            progress_point target{peer_tip};
            target.final_snapshot = true;
            // explicitly set the max slot to ensure that the progress is computed correctly
            if (!max_slot)
                max_slot = target.slot;
            if (max_slot && *max_slot < target.slot) {
                logger::info("user override of the target: up to {}", *max_slot);
                target.slot = *max_slot;
                target.end_offset = 0;
            }
            if (!peer.intersection() || (peer.intersection() < target && peer.intersection() < peer_tip)) {
                size_t retries = max_retries;
                for (;;) {
                    logger::info("syncing from {} to {}", peer.intersection(), target);
                    bool limit_reached = false;
                    const auto result = _cr.accept_sync(peer.intersection(), target, [&] {
                        limit_reached = _parent.sync_attempt(peer, max_slot);
                    });
                    if (result.committed) {
                        peer.intersection(_cr.tip());
                        retries = max_retries;
                    }
                    if (!result.failure) {
                        if (limit_reached)
                            break;
                        if (!result.committed)
                            throw error{"peer did not supply any blocks up to the requested target"};
                        if (!(peer.intersection() < target))
                            break;
                        _cr.repack(chunk_registry::repack_mode_t::merge_closed, repack_fragment_threshold);
                        continue;
                    }
                    try {
                        std::rethrow_exception(result.failure);
                    } catch (const cardano::network::transient_error &) {
                        if (result.committed && peer.intersection() == peer_tip)
                            break;
                        if (!result.committed && --retries == 0)
                            throw;
                    }
                    logger::info("retrying after a failure, attempts left: {}", retries);
                    _parent.wait_before_retry(std::chrono::seconds { 1 });
                }
            }
            _cr.save_state();
            logger::info("the validated tip: {}", _cr.tip());
            // the new chain's tip can be smaller but have a better chain, so compare for equality here
            return start_tip != _cr.tip();
        }

        chunk_registry &local_chain() noexcept
        {
            return _cr;
        }

        cardano::network::peer_selection &peer_list() noexcept
        {
            return _ps;
        }

        void on_progress(const std::string &name, uint64_t rel_pos, const uint64_t rel_target)
        {
            progress::get().update(name, rel_pos, rel_target);
        }
    private:
        syncer &_parent;
        chunk_registry &_cr;
        cardano::network::peer_selection &_ps;
        chunk_processor _proc {
            .on_progress = [this](const auto name, const auto rel_pos, const auto rel_target) {
                _parent.on_progress(name, rel_pos, rel_target);
            }
        };
    };

    syncer::syncer(chunk_registry &cr, cardano::network::peer_selection &ps)
        : _impl { std::make_unique<impl>(*this, cr, ps) }
    {
    }

    syncer::~syncer() =default;

    bool syncer::sync(const std::shared_ptr<peer_info> &peer, const cardano::optional_slot max_slot) try
    {
        if (!peer) [[unlikely]]
            throw error("peer must be initialized!");
        return _impl->sync(*peer, max_slot);
    } catch (...) {
        local_chain().save_snapshot_on_failure();
        throw;
    }

    chunk_registry &syncer::local_chain() noexcept
    {
        return _impl->local_chain();
    }

    cardano::network::peer_selection &syncer::peer_list() noexcept
    {
        return _impl->peer_list();
    }

    void syncer::wait_before_retry(const std::chrono::milliseconds delay)
    {
        std::this_thread::sleep_for(delay);
    }

    void syncer::on_progress(const std::string_view name, const uint64_t rel_pos, const uint64_t rel_target)
    {
        _impl->on_progress(std::string { name }, rel_pos, rel_target);
    }
}
