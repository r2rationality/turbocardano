/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/mutex.hpp>
#include <boost/multiprecision/cpp_int.hpp>
#include <deque>
#include <ranges>
#include <turbo/cardano/common/common.hpp>
#include <turbo/cardano/dijkstra/block.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/ledger/updates.hpp>
#include <turbo/chunk-registry.hpp>
#include <turbo/storage/replay.hpp>
#include <turbo/index/block-fees.hpp>
#include <turbo/index/timed-update.hpp>
#include <turbo/index/utxo.hpp>
#include <turbo/index/vrf.hpp>
#include <turbo/validator.hpp>
#include <turbo/txwit/validator.hpp>
#include <turbo/common/scope-exit.hpp>
#include <turbo/zpp.hpp>

namespace turbo::validator {
    using namespace cardano::ledger;

    struct overlay_slot {
        bool reserved = false;
        const cardano::key_hash *genesis_key = nullptr;
        const cardano::shelley_delegate *delegate = nullptr;
    };

    static uint64_t _ceil_product(const uint64_t n, const rational_u64 &r)
    {
        if (!r.denominator) [[unlikely]]
            throw error("invalid rational with a zero denominator");
        const auto product = boost::multiprecision::uint128_t { n } * r.numerator;
        return static_cast<uint64_t>((product + r.denominator - 1) / r.denominator);
    }

    static overlay_slot _overlay_slot(const uint64_t epoch, const uint64_t slot,
        const rational_u64 &d, const cardano::shelley_delegate_map &delegs,
        const cardano::config &cfg)
    {
        if (!d.denominator || d.numerator > d.denominator) [[unlikely]]
            throw error("invalid decentralization parameter");
        if (!d.numerator)
            return {};
        const auto first = static_cast<uint64_t>(cardano::slot::from_epoch(epoch, cfg));
        if (slot < first) [[unlikely]]
            throw error{"slot {} precedes epoch {}", slot, epoch};
        const auto s = slot - first;
        const auto position = _ceil_product(s, d);
        if (position >= _ceil_product(s + 1, d))
            return {};
        const auto &f = cfg.shelley_active_slots_coeff;
        if (!f.denominator || !f.numerator || f.numerator > f.denominator
                || delegs.empty()) [[unlikely]]
            throw error("the overlay schedule has no active-slot coefficient or genesis delegates");
        const auto asc_inv = f.denominator / f.numerator;
        if (!asc_inv || position % asc_inv)
            return { true, nullptr, nullptr };
        const auto idx = position / asc_inv % delegs.size();
        const auto it = std::next(delegs.begin(), idx);
        return { true, &it->first, &it->second };
    }

    snapshot snapshot::from_json(const json::value &j)
    {
        const auto &obj = j.as_object();
        snapshot snap {
            json::value_to<uint64_t>(obj.at("epoch")),
            json::value_to<uint64_t>(obj.at("endOffset")),
            json::value_to<uint64_t>(obj.at("lastSlot")),
            json::value_to<bool>(obj.at("exportable")),
            obj.at("trustedAuthorityEpoch").is_null()
                ? std::optional<uint64_t>{}
                : std::optional<uint64_t>{ json::value_to<uint64_t>(obj.at("trustedAuthorityEpoch")) },
            json::value_to<uint64_t>(obj.at("certifiedCoreOffset")),
            json::value_to<uint64_t>(obj.at("formatVersion"))
        };
        if (!obj.at("blockHash").is_null())
            snap.block_hash = cardano::block_hash::from_hex(json::value_to<std::string>(obj.at("blockHash")));
        snap.full_validation = json::value_to<bool>(obj.at("fullValidation"));
        return snap;
    }

    snapshot::snapshot(const cardano::ledger::state &st,
            std::optional<uint64_t> trusted_authority_epoch_, const uint64_t certified_core_offset_)
        : epoch { st.epoch() }, end_offset { st.end_offset() }, last_slot { st.last_slot() }, exportable { st.exportable() },
        trusted_authority_epoch { trusted_authority_epoch_ }, certified_core_offset { certified_core_offset_ }
    {
    }

    snapshot::snapshot(const uint64_t epoch_, const uint64_t end_offset_, const uint64_t last_slot_,
            const bool exportable_, const uint64_t format_version_)
        : snapshot { epoch_, end_offset_, last_slot_, exportable_, {}, 0, format_version_ }
    {
    }

    snapshot::snapshot(const uint64_t epoch_, const uint64_t end_offset_, const uint64_t last_slot_,
            const bool exportable_, std::optional<uint64_t> trusted_authority_epoch_, const uint64_t certified_core_offset_,
            const uint64_t format_version_)
        : epoch { epoch_ }, end_offset { end_offset_ }, last_slot { last_slot_ },
        exportable { exportable_ }, trusted_authority_epoch { trusted_authority_epoch_ }, certified_core_offset { certified_core_offset_ },
        format_version { format_version_ }
    {
    }

    json::object snapshot::to_json() const
    {
        return json::object {
            { "epoch", epoch },
            { "endOffset", end_offset },
            { "lastSlot", last_slot },
            { "exportable", exportable },
            { "trustedAuthorityEpoch", trusted_authority_epoch
                ? json::value(*trusted_authority_epoch) : json::value(nullptr) },
            { "certifiedCoreOffset", certified_core_offset },
            { "fullValidation", full_validation },
            { "formatVersion", format_version },
            { "blockHash", block_hash ? json::value(fmt::format("{}", *block_hash)) : json::value(nullptr) }
        };
    }

    bool snapshot::matches(const storage::chunk_map &chunks) const
    {
        if (!end_offset || format_version != snapshot_format_version || certified_core_offset > end_offset
                || !storage::matches_block_boundary(chunks, end_offset, last_slot))
            return false;
        if (!block_hash)
            return false;
        const auto chunk = chunks.lower_bound(end_offset - 1);
        const auto &blocks = chunk->second.blocks;
        const auto block = std::ranges::lower_bound(blocks, end_offset, {}, &storage::block_info::end_offset);
        return block != blocks.end() && block->hash == *block_hash;
    }

    indexer::indexer_map default_indexers(const std::string &data_dir, scheduler &sched)
    {
        const auto idx_dir = indexer::incremental::storage_dir(data_dir);
        auto indexers = indexer::default_list(data_dir, sched);
        indexers.emplace(std::make_shared<index::block_fees::indexer>(idx_dir, indexer::index_layout_t::block_fees, sched));
        indexers.emplace(std::make_shared<index::timed_update::indexer>(idx_dir, indexer::index_layout_t::timed_update, sched));
        indexers.emplace(std::make_shared<index::vrf::indexer>(idx_dir, indexer::index_layout_t::vrf, sched));
        indexers.emplace(std::make_shared<index::utxo::indexer>(idx_dir, indexer::index_layout_t::utxo, sched));
        return indexers;
    }

    struct undo_record_t {
        std::vector<uint8_vector> frames{};

        size_t bytes() const
        {
            size_t total = frames.capacity() * sizeof(uint8_vector);
            for (const auto &frame: frames)
                total += frame.capacity();
            return total;
        }

        void encode(const update_undo_t &undo, scheduler &sched)
        {
            static constexpr size_t frame_size = 4U << 20;
            const auto start = std::chrono::steady_clock::now();
            const auto raw = undo.encode();
            const auto encoded = std::chrono::steady_clock::now();
            frames.resize((raw.size() + frame_size - 1) / frame_size);
            const auto compress = [&](size_t i) {
                const auto offset = i * frame_size;
                const auto size = std::min(raw.size() - offset, frame_size);
                zstd::compress(frames[i], buffer{ raw.data() + offset, size }, 1);
                frames[i].shrink_to_fit();
            };
            if (frames.size() == 1 || sched.num_workers() < 4) {
                for (size_t i = 0; i < frames.size(); ++i)
                    compress(i);
            } else {
                static const std::string group{ "ledger-state:compress-undo" };
                sched.wait_all(group, [&](const auto &, const auto &submit) {
                    for (size_t i = 0; i < frames.size(); ++i)
                        submit({ 1000, group, [&, i] { compress(i); } });
                });
                using ms_t = std::chrono::duration<double, std::milli>;
                logger::debug("ledger undo epoch: {} raw bytes: {} retained bytes: {} encode_ms: {:.3f} compress_ms: {:.3f}",
                    undo.epoch(), raw.size(), bytes(), ms_t{ encoded - start }.count(),
                    ms_t{ std::chrono::steady_clock::now() - encoded }.count());
            }
        }

        update_undo_t decode() const
        {
            size_t size = 0;
            for (const auto &frame: frames) {
                const auto len = zstd::decompressed_size(frame);
                if (len > zstd::max_zstd_buffer || len > std::numeric_limits<size_t>::max() - size) [[unlikely]]
                    throw error("invalid undo frame size");
                size += len;
            }
            uint8_vector raw(size);
            std::span<uint8_t> remaining{ raw };
            for (const auto &frame: frames) {
                auto dest = remaining.first(zstd::decompressed_size(frame));
                zstd::decompress(dest, frame);
                remaining = remaining.subspan(dest.size());
            }
            return update_undo_t::decode(raw);
        }
    };

    struct undo_segment_t {
        uint64_t begin, end;
        size_t num_blocks;
        bool full;
        std::optional<uint64_t> authority;
        uint64_t core;
        std::vector<undo_record_t> records{};

        static constexpr auto serialize(auto &archive, auto &v)
        {
            return archive(v.begin, v.end, v.num_blocks, v.full, v.authority, v.core, v.records);
        }

        size_t bytes() const
        {
            size_t total = sizeof(*this) + records.capacity() * sizeof(undo_record_t);
            for (const auto &record: records)
                total += record.bytes();
            return total;
        }

        void revert(cardano::ledger::state &ledger) const
        {
            for (const auto &record: std::views::reverse(records))
                ledger.rollback(record.decode());
            if (ledger.end_offset() != begin) [[unlikely]]
                throw error("undo did not reach the segment boundary");
        }
    };

    struct undo_history_t {
        std::deque<undo_segment_t> segments{};
        size_t bytes = 0, num_blocks = 0;
        uint64_t pruned_through = 0;

        uint64_t begin_offset(uint64_t end) const
        {
            return segments.empty() ? end : segments.front().begin;
        }

        void account(const undo_segment_t &segment)
        {
            bytes += segment.bytes();
            num_blocks += segment.num_blocks;
        }

        void discard(const undo_segment_t &segment)
        {
            bytes -= segment.bytes();
            num_blocks -= segment.num_blocks;
        }

        void prune(uint64_t valid, uint64_t k)
        {
            if (valid > pruned_through) {
                pruned_through = valid;
                auto available = num_blocks;
                for (const auto &segment: std::views::reverse(segments)) {
                    if (segment.end <= valid)
                        break;
                    available -= segment.num_blocks;
                }
                while (!segments.empty() && available >= k && available - k >= segments.front().num_blocks) {
                    available -= segments.front().num_blocks;
                    discard(segments.front());
                    segments.pop_front();
                }
            }
        }

        uint8_vector encode() const
        {
            auto data = zpp::serialize(segments);
            data << crypto::blake2b::digest<cardano::block_hash>(data);
            return data;
        }

        void load(const buffer data, uint64_t end)
        {
            constexpr auto hash_size = sizeof(cardano::block_hash);
            if (data.size() < hash_size) [[unlikely]]
                throw error("missing undo checksum");
            const auto payload = data.subbuf(0, data.size() - hash_size);
            if (data.subbuf(payload.size()) != static_cast<buffer>(crypto::blake2b::digest<cardano::block_hash>(payload))) [[unlikely]]
                throw error("invalid undo checksum");
            if (zpp::deserialize(segments, payload) != payload.size()) [[unlikely]]
                throw error("invalid undo history");
            bytes = num_blocks = 0;
            for (const auto &segment: std::views::reverse(segments)) {
                if (segment.end != end || segment.begin >= end || !segment.num_blocks || segment.records.empty()) [[unlikely]]
                    throw error("discontinuous undo history");
                end = segment.begin;
                account(segment);
            }
        }
    };

    struct incremental::impl {
        impl(chunk_registry &cr, const storage::chunk_map &chunks, const bool validate_vrf, const std::optional<validation_mode> mode, size_t max_undo_bytes)
        : _cr { cr }, _validate_vrf { validate_vrf },
            _validate_dir { chunk_registry::init_db_dir((_cr.data_dir() / "validate").string()) },
            _state_path { (_validate_dir / "state.json").string() },
            _state { _cr.config(), _cr.sched(), cardano::ledger::state::init_mode::empty },
            _witnesses { _cr, _state }, _mode { mode.value_or(cr.continuous() ? validation_mode::full : validation_mode::none) }
        {
            _undo_limit = max_undo_bytes ? max_undo_bytes
                : std::max<size_t>(size_t{ 1 } << 30, storage::chunk_work_policy_t::default_budget(cr.sched().num_workers()));
            _witnesses.on_undo([this](auto &&undo) { _record(std::move(undo)); });
            _load_state(chunks);
            if (!std::filesystem::exists(_state_path)) {
                _save_metadata(_state_path);
            }
            _cr.register_processor(_proc);
            if (!_validate_vrf)
                logger::warn("block VRF proof and leader eligibility validation is disabled");
            logger::info("protocol magic: {} byron genesis: {}", _cr.config().byron_protocol_magic, _cr.config().byron_genesis_hash);
        }

        ~impl()
        {
            _cr.remove_processor(_proc);
        }

        void my_truncate(const cardano::optional_point &new_tip, const bool track)
        {
            const auto target = new_tip ? new_tip->end_offset : 0;
            if (track) {
                _committed_snapshot = _snapshot;
                _committed_time = _last_snapshot_time;
            }
            if (_replay_failed || _validation_failed || _state.end_offset() > target) {
                _rewind(target);
                if (_state.end_offset() < target)
                    recover();
            }
            if (_snapshot && _snapshot->end_offset > target) {
                _cr.remover().mark(_storage_path("ledger", _snapshot->end_offset));
                _snapshot.reset();
            }
        }

        uint64_t my_end_offset() const
        {
            return _state.valid_end_offset(_applied_offset.load(std::memory_order_acquire));
        }

        validation_mode validation(const validation_mode mode)
        {
            if (_cr.tx())
                throw error{"cannot change validation mode during an import"};
            const auto previous = std::exchange(_mode, mode);
            if (mode == validation_mode::full && !_full_validation && _state.end_offset()) {
                try {
                    _rewind(0);
                    recover();
                } catch (...) {
                    _mode = previous;
                    _rewind(0);
                    recover();
                    throw;
                }
            }
            return previous;
        }

        void my_start_tx()
        {
            _replay_failed = false;
            _validation_failed = false;
            _next_tasks.clear();
            _snapshot_tip_height = _cr.tx()->target ? _cr.tx()->target->height : std::nullopt;
            _final_snapshot = _cr.tx()->target && _cr.tx()->target->final_snapshot;
            _pending_commit_offset.reset();
        }

        void flush()
        {
            if (_cr.num_bytes() > _state.end_offset())
                _drain_validation(false);
            _prune_undo(true);
            _check_budget();
            if (_validation_failed) [[unlikely]]
                throw error("cannot commit after a validation failure");
            if (my_end_offset() != _state.end_offset() || _state.end_offset() != _cr.num_bytes()) [[unlikely]] {
                throw error{"validation reached offset {}, ledger {}, stored chain {}",
                    my_end_offset(), _state.end_offset(), _cr.num_bytes()};
            }
            _request_commit_if_ready();
        }

        void my_prepare_tx()
        {
            timer t { "validator::_prepare_tx" };
            const auto recovering = std::exchange(_replay_failed, false);
            flush();
            const auto turbo_tail = _mode == validation_mode::turbo && _state.end_offset() > _cr.tx()->start_offset();
            if (turbo_tail)
                _validate_tail();
            _prune_undo(false);
            if (turbo_tail || recovering || _pending_commit_offset || (!_snapshot && _committed_snapshot))
                _save_current_snapshot(true);
        }

        void my_stage_tx()
        {
            for (const auto &snap: snapshots())
                _cr.stage_output(std::filesystem::path { "validate" } / fmt::format("ledger-{:013}.bin", snap.end_offset));
            _save_metadata(_cr.stage_path("validate/state.json"));
            _cr.stage_output("validate/state.json");
        }

        void save_snapshot(const bool force)
        {
            if (_cr.tx() || _validation_running || my_end_offset() != _state.end_offset())
                throw error("saving a snapshot requires idle, completed validation");
            const auto previous = _snapshot;
            const auto previous_time = _last_snapshot_time;
            try {
                // Snapshot bytes are published before metadata; old files remain until
                // the registry reclaims them after this atomic metadata replacement.
                _save_current_snapshot(force);
                _save_metadata(_state_path);
            } catch (...) {
                if (_snapshot && _snapshot != previous)
                    _cr.remover().mark(_storage_path("ledger", _snapshot->end_offset));
                _snapshot = previous;
                _last_snapshot_time = previous_time;
                for (const auto &snap: snapshots())
                    _cr.remover().unmark(_storage_path("ledger", snap.end_offset));
                throw;
            }
        }

        void request_commit()
        {
            if (!_pending_commit_offset && _state.end_offset()) {
                _pending_commit_offset = _state.end_offset();
            }
            _request_commit_if_ready();
        }

        void recover()
        {
            if (_state.end_offset() < _cr.num_bytes()) {
                _apply_ledger_updates_fast();
                _remove_temporary_data();
            }
        }

        std::optional<uint64_t> prepare_prefix_recovery()
        {
            std::optional<uint64_t> validated;
            if (_validation_failed) {
                _replay_failed = true;
                validated = my_end_offset();
            }
            return validated;
        }

        void my_rollback_tx()
        {
            _rewind(_cr.tx()->start_offset());
            _snapshot = std::exchange(_committed_snapshot, {});
            _last_snapshot_time = _committed_time;
            for (const auto &snap: snapshots())
                _cr.remover().unmark(_storage_path("ledger", snap.end_offset));
            _replay_failed = false;
            _remove_temporary_data();
        }

        void my_commit_tx()
        {
            _committed_snapshot.reset();
            // Disk state was installed by the registry journal. Temporary ledger
            // indexes belonged to the staging directory and were discarded with it.
            for (const auto &[name, index]: _cr.indexer().indexers()) {
                if (!index->mergeable())
                    index->reset();
            }
        }

        void my_on_epoch_update(const uint64_t epoch, const epoch_info &info)
        {
            mutex::unique_lock lk { _next_task_mutex };
            auto &work = _next_tasks.try_emplace(epoch, info.first_slot(), info.last_slot()).first->second;
            work.slots = cardano::slot_range {
                std::min(work.slots.min(), info.first_slot()), std::max(work.slots.max(), info.last_slot())
            };
            work.chunks.insert(work.chunks.end(), info.chunks().begin(), info.chunks().end());
            _schedule_validation(false);
        }

        cardano::amount unspent_reward(const cardano::stake_ident &id) const
        {
            return _state.unspent_reward(id);
        }

        cardano::optional_point core_tip() const
        {
            timer t { "core_tip estimation", logger::level::debug };
            if (!_validate_vrf || _cr.empty())
                return {};
            if (_cr.crbegin()->era < 2)
                return _byron_core_tip();
            const auto epoch = _state.epoch();
            if (!_trusted_shelley_authority_epoch || *_trusted_shelley_authority_epoch < epoch)
                return _saved_certified_core();
            if (const auto current = _shelley_core_tip(epoch, _state.pool_stake_dist(),
                    _state.params().decentralization, _state.shelley_delegs_schedule()); current)
                return current;
            return _saved_certified_core();
        }

        cardano::optional_point _saved_certified_core() const
        {
            if (_certified_core)
                return _certified_core;
            if (_certified_core_offset) {
                try {
                    const auto block = _cr.find_block_by_offset(_certified_core_offset - 1);
                    if (block.end_offset() != _certified_core_offset) [[unlikely]]
                        throw error("not a block boundary");
                    return block.point();
                } catch (const std::exception &ex) {
                    logger::warn("ignoring certified core offset {}: {}", _certified_core_offset, ex.what());
                }
            }
            return {};
        }

        void _set_certified_core(cardano::optional_point core)
        {
            _certified_core = std::move(core);
            _certified_core_offset = _certified_core ? _certified_core->end_offset : 0;
        }

#include <turbo/cardano/ledger/rules/chain/block.ipp>

        cardano::optional_point _export_point(const cardano::optional_point &tip) const
        {
            cardano::optional_point point;
            if (_snapshot && _snapshot->exportable && tip) {
                auto offset = _snapshot->end_offset;
                for (const auto &segment: std::views::reverse(_undo.segments)) {
                    if (offset <= tip->end_offset)
                        break;
                    if (segment.end == offset)
                        offset = segment.begin;
                }
                if (offset && offset <= tip->end_offset) {
                    const auto block = _cr.find_block_by_offset(offset - 1);
                    if (block.era >= 2)
                        point = block.point();
                }
            }
            return point;
        }

        cardano::optional_slot can_export(const cardano::optional_point &immutable_tip) const
        {
            const auto point = _export_point(immutable_tip);
            return point ? cardano::optional_slot{ point->slot } : cardano::optional_slot{};
        }

        std::string node_export(const std::filesystem::path &ledger_dir, const cardano::optional_point &immutable_tip,
            const int prio_base, const cardano::ledger::node_format format)
        {
            std::string path;
            visit_exportable_state(immutable_tip, format == cardano::ledger::node_format::v11_1_3,
                [&](auto &state, const auto &tip) {
                    path = (ledger_dir / fmt::format("{}_dt", tip.slot)).string();
                    state.save_node(path, tip, prio_base, format);
                });
            return path;
        }

        void visit_exportable_state(const cardano::optional_point &immutable_tip, const bool exact, const export_visitor &visit)
        {
            const auto point = _export_point(immutable_tip);
            if (!point || (exact && (point->slot != immutable_tip->slot || point->hash != immutable_tip->hash
                    || point->height != immutable_tip->height || point->end_offset != immutable_tip->end_offset)))
                throw error("no exportable ledger state at the requested chain point");
            cardano::ledger::state temporary{ _cr.config(), _cr.sched(), cardano::ledger::state::init_mode::empty };
            if (_snapshot->end_offset > point->end_offset) {
                undo_history_t saved{};
                temporary.load_zpp(_storage_path("ledger", _snapshot->end_offset), [&](buffer bytes) {
                    saved.load(bytes, _snapshot->end_offset);
                });
                for (const auto &segment: std::views::reverse(saved.segments)) {
                    if (temporary.end_offset() == point->end_offset)
                        break;
                    if (segment.end == temporary.end_offset())
                        segment.revert(temporary);
                }
                temporary.set_subchains(_validated_prefix(point->end_offset));
            } else {
                load_snapshot(temporary, *_snapshot);
            }
            if (temporary.end_offset() != point->end_offset || temporary.last_slot() != point->slot) [[unlikely]]
                throw error("ledger does not match the requested export point");
            visit(temporary, *point);
        }

        const cardano::ledger::state &state() const
        {
            return _state;
        }

        undo_window_t undo_window() const
        {
            if (_cr.tx()) [[unlikely]]
                throw error("inspect undo after validation has finished");
            return { _undo.begin_offset(_state.end_offset()), _undo.segments.size(), _undo.bytes };
        }

        std::span<const snapshot> snapshots() const
        {
            return _snapshot ? std::span<const snapshot>{ &*_snapshot, 1 } : std::span<const snapshot>{};
        }

        void load_snapshot(cardano::ledger::state &st, const snapshot &snap) const
        {
            st.load_zpp(_storage_path("ledger", snap.end_offset));
            if (st.end_offset() != snap.end_offset) [[unlikely]]
                throw error{"loaded state does not match the recorded end offset: {} != {}", st.end_offset(), snap.end_offset};
            if (st.end_offset() != st.valid_end_offset()) [[unlikely]]
                throw error{"validator state is in inconsistent state valid_end_offset: {} vs end_offset: {}", st.valid_end_offset(), st.end_offset()};
        }
    private:
        struct epoch_work_t {
            cardano::slot_range slots;
            storage::chunk_cptr_list chunks{};
            size_t next = 0;

            epoch_work_t(const uint64_t first, const uint64_t last) : slots { first, last } {}
            explicit epoch_work_t(const uint64_t slot) : slots { slot } {}
        };
        using epoch_task_map_t = std::map<uint64_t, epoch_work_t>;

        chunk_registry &_cr;
        const bool _validate_vrf;
        const std::filesystem::path _validate_dir;
        const std::string _state_path;
        cardano::ledger::state _state;
        txwit::processor _witnesses;
        validation_mode _mode;
        bool _full_validation = true;
        bool _replay_witnesses = false;
        bool _replay_failed = false;
        cardano::optional_point _witness_from {};
        std::atomic_uint64_t _applied_offset { 0 };
        std::optional<uint64_t> _trusted_shelley_authority_epoch {};
        cardano::optional_point _certified_core {};
        uint64_t _certified_core_offset = 0;
        std::atomic_bool _validation_running { false };
        std::atomic_bool _validation_failed { false };
        mutable mutex::unique_lock::mutex_type _next_task_mutex alignas(mutex::alignment) {};
        epoch_task_map_t _next_tasks {};
        size_t _undo_limit = 0;
        undo_history_t _undo{};
        std::optional<snapshot> _snapshot{}, _committed_snapshot{};
        std::chrono::steady_clock::time_point _committed_time{};
        std::optional<uint64_t> _snapshot_tip_height {};
        bool _final_snapshot = false;
        std::optional<uint64_t> _pending_commit_offset {};
        std::chrono::steady_clock::time_point _last_snapshot_time = std::chrono::steady_clock::now();
        chunk_processor _proc {
            .end_offset=[this] { return my_end_offset(); },
            .start_tx=[this] { my_start_tx(); },
            .prepare_tx=[this] { my_prepare_tx(); },
            .rollback_tx=[this] { my_rollback_tx(); },
            .commit_tx=[this] { my_commit_tx(); },
            .truncate=[this](const auto &new_tip, const auto track) { my_truncate(new_tip, track); },
            .on_block_validate=[this](const auto &block) { my_on_block_validate(block); },
            .on_epoch_update=[this](const auto epoch, const auto &info) { my_on_epoch_update(epoch, info); },
            .on_chunk_data=[this](const auto &chunk, const auto bytes) {
                if (_mode == validation_mode::full)
                    _witnesses.cache(chunk.data_hash, bytes);
            },
            .stage_tx=[this] { my_stage_tx(); }
        };

        using authority_control_map = std::map<uint64_t, uint64_t>;

        authority_control_map _authority_controls(const cardano::ledger::timed_update_list &updates) const
        {
            authority_control_map controls {};
            for (const auto &item: updates) {
                std::visit([&](const auto &update) {
                    using T = std::decay_t<decltype(update)>;
                    uint64_t activation = 0;
                    if constexpr (std::is_same_v<T, cardano::genesis_deleg_cert>) {
                        if (item.loc.slot > std::numeric_limits<uint64_t>::max()
                                - _cr.config().shelley_stability_window) [[unlikely]]
                            throw error("shelley genesis delegation activation slot overflows");
                        activation = item.loc.slot + _cr.config().shelley_stability_window;
                    } else if constexpr (std::is_same_v<T, cardano::param_update_proposal>) {
                        if (_state.params().protocol_ver.major >= 2 && update.update.decentralization) {
                            const auto epoch = _cr.make_slot(item.loc.slot).epoch();
                            if (!update.epoch || *update.epoch == epoch) {
                                const auto next_epoch = cardano::slot::from_epoch(epoch + 1, _cr.config());
                                if (item.loc.slot < next_epoch - 2 * _cr.config().shelley_stability_window)
                                    activation = next_epoch;
                            } else if (*update.epoch == epoch + 1) {
                                activation = cardano::slot::from_epoch(epoch + 2, _cr.config());
                            }
                        }
                    }
                    if (activation) {
                        const auto [it, created] = controls.try_emplace(item.loc.slot, activation);
                        if (!created && activation < it->second)
                            it->second = activation;
                    }
                }, item.update);
            }
            return controls;
        }

        void _certify_authority_controls(const authority_control_map &controls, const uint64_t epoch)
        {
            for (const auto &[slot, activation]: controls) {
                if (_authority_control_confirmed(slot, activation, epoch)) {
                    logger::debug("authority control at slot {} was certified before activation at slot {}",
                        slot, activation);
                    continue;
                }
                logger::warn("authority control at slot {} was not certified before activation at slot {}; "
                    "freezing the certified core at end offset {}", slot, activation, _certified_core_offset);
                _trusted_shelley_authority_epoch.reset();
                return;
            }
        }

        struct quorum_weight {
            using wide = boost::multiprecision::uint256_t;
            wide signed_weight = 0;
            wide pool_unit;
            wide genesis_unit;
            wide threshold;

            quorum_weight(const operating_pool_map &dist, const rational_u64 &d, const size_t num_genesis)
            {
                if (!d.denominator || d.numerator > d.denominator) [[unlikely]]
                    throw error("invalid decentralization parameter");
                if (d.numerator && !num_genesis) [[unlikely]]
                    throw error("a positive decentralization parameter requires genesis delegates");
                const wide n = num_genesis ? num_genesis : 1;
                const wide total = dist.total_stake ? dist.total_stake : 1;
                pool_unit = wide { d.denominator - d.numerator } * n;
                genesis_unit = wide { d.numerator } * total;
                threshold = wide { d.denominator } * total * n;
            }

            bool majority() const
            {
                return 2 * signed_weight > threshold;
            }
        };

        void _add_shelley_signer(const cardano::block_info &block, const uint64_t epoch,
            const operating_pool_map &dist, const rational_u64 &d,
            const cardano::shelley_delegate_map &delegs, flat_set<cardano::pool_hash> &seen_pools,
            flat_set<cardano::key_hash> &seen_genesis, quorum_weight &weight) const
        {
            if (block.era < 2)
                return;
            const auto overlay = _overlay_slot(epoch, block.slot, d, delegs, _cr.config());
            if (overlay.reserved) {
                if (overlay.delegate && block.pool_id == overlay.delegate->delegate
                        && seen_genesis.emplace(*overlay.genesis_key).second)
                    weight.signed_weight += weight.genesis_unit;
            } else if (const auto pool_it = dist.find(block.pool_id); pool_it != dist.end()) {
                if (seen_pools.emplace(block.pool_id).second)
                    weight.signed_weight += quorum_weight::wide { pool_it->second.active_stake } * weight.pool_unit;
            }
        }

        bool _authority_control_confirmed(const uint64_t source_slot, const uint64_t activation_slot,
            const uint64_t epoch) const
        {
            if (!_validate_vrf || !_trusted_shelley_authority_epoch
                    || *_trusted_shelley_authority_epoch < epoch || activation_slot <= source_slot)
                return false;
            const auto &delegs = _state.shelley_delegs_schedule();
            const auto &d = _state.params().decentralization;
            if (!delegs.complete && d.numerator)
                return false;
            const auto epoch_end = static_cast<uint64_t>(cardano::slot::from_epoch(
                epoch + 1, _cr.config())) - 1;
            auto last_slot = std::min(activation_slot - 1, epoch_end);
            if (d.numerator) {
                if (const auto next = delegs.changes.upper_bound(source_slot);
                        next != delegs.changes.end() && next->first <= last_slot)
                    last_slot = next->first - 1;
            }
            if (last_slot <= source_slot)
                return false;

            const auto &dist = _state.pool_stake_dist();
            flat_set<cardano::pool_hash> seen_pools {};
            flat_set<cardano::key_hash> seen_genesis {};
            quorum_weight weight { dist, d, delegs.initial.size() };
            auto end = _cr.latest_block_before_or_at_slot(last_slot);
            if (end == _cr.cend())
                return false;
            for (storage::const_reverse_iterator rit { ++end }, rend = _cr.crend(); rit != rend; ++rit) {
                if (rit->slot <= source_slot || _cr.make_slot(rit->slot).epoch() < epoch)
                    break;
                const auto &block_delegs = d.numerator ? delegs.at(rit->slot) : delegs.initial;
                _add_shelley_signer(*rit, epoch, dist, d, block_delegs,
                    seen_pools, seen_genesis, weight);
                if (weight.majority())
                    return true;
            }
            return false;
        }

        cardano::optional_point _shelley_core_tip(const uint64_t epoch, const operating_pool_map &dist,
            const rational_u64 &d, const cardano::shelley_delegate_schedule &delegs) const
        {
            if (!delegs.complete && d.numerator)
                return {};
            const auto epoch_start = static_cast<uint64_t>(
                cardano::slot::from_epoch(epoch, _cr.config()));
            const auto authority_start = d.numerator && !delegs.changes.empty()
                ? std::max(epoch_start, delegs.changes.rbegin()->first) : epoch_start;
            flat_set<cardano::pool_hash> seen_pools {};
            flat_set<cardano::key_hash> seen_genesis {};
            quorum_weight weight { dist, d, delegs.initial.size() };
            auto end = _cr.latest_block_before_or_at_slot(
                static_cast<uint64_t>(cardano::slot::from_epoch(epoch + 1, _cr.config())) - 1);
            if (end == _cr.cend())
                return {};
            for (storage::const_reverse_iterator rit { ++end }, rend = _cr.crend(); rit != rend; ++rit) {
                const auto block_epoch = _cr.make_slot(rit->slot).epoch();
                if (block_epoch < epoch || rit->slot < authority_start)
                    return weight.majority() ? cardano::optional_point { rit->point() } : cardano::optional_point {};
                if (weight.majority())
                    return rit->point();
                const auto &block_delegs = d.numerator ? delegs.at(rit->slot) : delegs.initial;
                _add_shelley_signer(*rit, epoch, dist, d, block_delegs,
                    seen_pools, seen_genesis, weight);
            }
            return {};
        }

        cardano::optional_point _byron_core_tip() const
        {
            flat_set<cardano::pool_hash> issuers {};
            for (const auto &issuer: _cr.config().byron_issuers)
                issuers.emplace(crypto::blake2b::digest<cardano::pool_hash>(issuer));
            flat_set<cardano::pool_hash> seen {};
            auto rit = _cr.crbegin();
            if (_cr.config().shelley_start_known()) {
                const auto shelley_start = _cr.config().shelley_start_slot();
                if (!shelley_start)
                    return {};
                auto end = _cr.latest_block_before_or_at_slot(shelley_start - 1);
                if (end == _cr.cend())
                    return {};
                rit = storage::const_reverse_iterator { ++end };
            }
            for (const auto rend = _cr.crend(); rit != rend; ++rit) {
                if (2 * seen.size() > issuers.size())
                    return rit->point();
                if (rit->era == 1 && issuers.contains(rit->pool_id))
                    seen.emplace(rit->pool_id);
            }
            return {};
        }

        void _advance_trusted_authority(const uint64_t new_epoch)
        {
            if (!_validate_vrf)
                return;
            const auto &cfg = _cr.config();
            if (!cfg.shelley_start_known() || new_epoch < cfg.shelley_start_epoch())
                return;
            const auto root = cfg.shelley_start_epoch() + 1;
            if (new_epoch == cfg.shelley_start_epoch()) {
                _set_certified_core(_byron_core_tip());
                _trusted_shelley_authority_epoch = root;
                return;
            }
            bool previous_epoch_certified = false;
            if (_trusted_shelley_authority_epoch
                    && *_trusted_shelley_authority_epoch >= new_epoch - 1) {
                if (const auto core = _shelley_core_tip(new_epoch - 1, _state.pool_stake_dist(),
                        _state.params().decentralization, _state.shelley_delegs_schedule()); core) {
                    _set_certified_core(core);
                    previous_epoch_certified = true;
                }
            }
            if (new_epoch > root && _trusted_shelley_authority_epoch
                    && *_trusted_shelley_authority_epoch >= new_epoch - 1
                    && previous_epoch_certified) {
                _trusted_shelley_authority_epoch = new_epoch;
            }
        }

        void _load_state(const storage::chunk_map &chunks)
        {
            std::string known;
            if (std::filesystem::exists(_state_path)) {
                try {
                    const auto metadata = json::load(_state_path);
                    const auto &entries = metadata.as_array();
                    if (!entries.empty()) {
                        const auto snap = snapshot::from_json(entries.back());
                        if (entries.size() != 1 || !snap.matches(chunks) || (_mode == validation_mode::full && !snap.full_validation))
                            throw error("checkpoint does not match the stored chain or validation mode");
                        const auto path = _storage_path("ledger", snap.end_offset);
                        if (!std::filesystem::is_regular_file(path))
                            throw error("missing ledger checkpoint");
                        _state.load_zpp(path, [&](buffer bytes) { _undo.load(bytes, snap.end_offset); });
                        if (_state.end_offset() != snap.end_offset || _state.last_slot() != snap.last_slot) [[unlikely]]
                            throw error("checkpoint does not match its recorded boundary");
                        if (_undo.begin_offset(snap.end_offset) && _undo.num_blocks < _cr.config().shelley_security_param) [[unlikely]]
                            throw error("incomplete checkpoint undo window");
                        _snapshot = snap;
                        _trusted_shelley_authority_epoch = snap.trusted_authority_epoch;
                        _certified_core_offset = snap.certified_core_offset;
                        _full_validation = snap.full_validation;
                        known = path;
                        _cr.remover().unmark(path);
                    }
                } catch (const std::exception &ex) {
                    logger::warn("cannot use validator checkpoint, replaying stored blocks: {}", ex.what());
                    _undo = {};
                    _save_metadata(_state_path);
                }
            }
            if (!_snapshot)
                _state.clear();
            _check_budget();
            for (const auto &entry: std::filesystem::directory_iterator(_validate_dir)) {
                const auto path = std::filesystem::weakly_canonical(entry.path()).string();
                if (entry.is_regular_file() && path != _state_path && path != known)
                    _cr.remover().mark(path);
            }
            _applied_offset.store(_state.end_offset(), std::memory_order_release);
            _validation_running = false;
            _validation_failed = false;
            _witnesses.reset();
        }

        void _save_metadata(const std::string &path) const
        {
            json::array entries{};
            if (_snapshot)
                entries.emplace_back(_snapshot->to_json());
            json::save_pretty(path, entries);
        }

        void _record(update_undo_t &&undo)
        {
            try {
                undo_record_t record{};
                record.encode(undo, _cr.sched());
                _undo.segments.back().records.emplace_back(std::move(record));
            } catch (...) {
                _state.rollback(std::move(undo));
                throw;
            }
        }

        void _revert(const undo_segment_t &segment)
        {
            segment.revert(_state);
            _full_validation = segment.full;
            _trusted_shelley_authority_epoch = segment.authority;
            _certified_core.reset();
            _certified_core_offset = segment.core;
        }

        void _rewind(const uint64_t target)
        {
            _validation_failed = false;
            _validation_running = false;
            _next_tasks.clear();
            if (target < _undo.begin_offset(_state.end_offset())) {
                logger::info("requested offset {} precedes retained undo, rebuilding from genesis", target);
                _undo = {};
                _state.clear();
                _full_validation = true;
                _trusted_shelley_authority_epoch.reset();
                _set_certified_core({});
            }
            while (_state.end_offset() > target) {
                const auto &last = _undo.segments.back();
                _revert(last);
                _undo.discard(last);
                _undo.segments.pop_back();
            }
            _undo.pruned_through = 0;
            _state.set_subchains(_validated_prefix(_state.end_offset()));
            _applied_offset.store(_state.end_offset(), std::memory_order_release);
            _witnesses.reset();
        }

        void _prune_undo(const bool speculative)
        {
            auto valid = my_end_offset();
            const auto k = _cr.config().shelley_security_param;
            if (valid > _undo.pruned_through && _undo.num_blocks > k) {
                if (speculative && _mode == validation_mode::turbo) {
                    const auto core = core_tip();
                    valid = std::min(valid, std::max(_cr.tx()->start_offset(), core ? core->end_offset : 0));
                }
                _undo.prune(valid, k);
            }
        }

        void _validate_tail()
        {
            auto from = _cr.tx()->start;
            if (const auto core = core_tip(); core && (!from || core->end_offset > from->end_offset))
                from = core;
            const auto target = _state.end_offset();
            const auto first_checked = from ? from->end_offset : 0;
            if (first_checked == target)
                return;
            _rewind(first_checked);
            _witness_from = from;
            _replay_witnesses = true;
            scope_exit reset { [&] {
                _witness_from.reset();
                _replay_witnesses = false;
            }};
            try {
                _apply_ledger_updates_fast();
                if (_state.end_offset() != target || my_end_offset() != target) [[unlikely]]
                    throw error{"turbo witness replay did not reach the candidate tip"};
            } catch (const std::exception &ex) {
                _replay_failed = true;
                throw deferred_validation_error{ my_end_offset(), ex };
            }
        }

        std::string _storage_path(const std::string_view &prefix, uint64_t end_offset) const
        {
            return _cr.read_path(std::filesystem::path { "validate" } / fmt::format("{}-{:013}.bin", prefix, end_offset));
        }

        subchain_list _validated_prefix(const uint64_t end_offset) const
        {
            if (!end_offset)
                return {};
            const auto &first_block = _cr.chunks().begin()->second.blocks.front();
            const auto &last_block = _cr.find_block_by_offset(end_offset - 1);
            // Heights can start at zero and Byron boundary blocks can share a
            // height. Count the stored prefix, including a partial final chunk.
            size_t num_blocks = 0;
            for (const auto &[offset, chunk]: _cr.chunks()) {
                if (chunk.offset >= end_offset)
                    break;
                if (chunk.end_offset() <= end_offset) {
                    num_blocks += chunk.blocks.size();
                } else {
                    const auto end = std::lower_bound(chunk.blocks.begin(), chunk.blocks.end(), end_offset,
                        [](const auto &block, const auto limit) { return block.offset < limit; });
                    num_blocks += static_cast<size_t>(end - chunk.blocks.begin());
                    break;
                }
            }
            subchain_list tmp_sc {};
            tmp_sc.add(subchain { 0, end_offset, num_blocks, num_blocks,
                first_block.slot, first_block.hash, last_block.slot, last_block.hash });
            return tmp_sc;
        }

        void _save_state_snapshot()
        {
            timer t {
                fmt::format("saved the ledger's state snapshot epoch: {} end_offset: {}", _state.epoch(), _state.end_offset()),
                    logger::level::info };
            const auto relative = std::filesystem::path { "validate" } / fmt::format("ledger-{:013}.bin", _state.end_offset());
            const auto path = _cr.tx() ? _cr.stage_path(relative) : (_cr.data_dir() / relative).string();
            if (my_end_offset() != _state.end_offset()) [[unlikely]]
                throw error("cannot persist an unvalidated ledger tip");
            _state.save_zpp(path, [&] { return _undo.encode(); });
            snapshot latest { _state, _trusted_shelley_authority_epoch,
                _certified_core_offset };
            latest.block_hash = _cr.find_block_by_offset(latest.end_offset - 1).hash;
            latest.full_validation = _full_validation && _validate_vrf;
            for (const auto &old: snapshots())
                _cr.remover().mark(_storage_path("ledger", old.end_offset));
            _cr.remover().unmark(path);
            _snapshot.emplace(std::move(latest));
        }

        void _save_current_snapshot(const bool force)
        {
            const auto upgrade = _snapshot && !_snapshot->full_validation && _full_validation && _validate_vrf;
            if (!_state.end_offset() || (!upgrade && _snapshot && _snapshot->end_offset == _state.end_offset()))
                return;
            const auto height = _cr.find_block_by_offset(_state.end_offset() - 1).height;
            const auto k = _cr.config().shelley_security_param;
            const auto latest_height = !_snapshot ? std::optional<uint64_t> {}
                : _cr.find_block_by_offset(_snapshot->end_offset - 1).height;
            if (!force && !upgrade && !snapshot_policy::due(height, _snapshot_tip_height, latest_height, k,
                    std::chrono::steady_clock::now() - _last_snapshot_time, _final_snapshot))
                return;
            const auto begin = _undo.begin_offset(_state.end_offset());
            if (begin && _undo.num_blocks < k) {
                // A shortened branch can need predecessors already pruned at the old tip.
                _replay_witnesses = _full_validation;
                scope_exit reset{ [&] { _replay_witnesses = false; } };
                _rewind(0);
                recover();
            }
            _save_state_snapshot();
            _last_snapshot_time = std::chrono::steady_clock::now();
        }

        void _request_commit_if_ready()
        {
            if (!_pending_commit_offset || _state.end_offset() < *_pending_commit_offset)
                return;
            if (_mode != validation_mode::turbo || !_validate_vrf) {
                _cr.request_commit();
                return;
            }
            const auto core = core_tip();
            if (core && core->end_offset >= *_pending_commit_offset)
                _cr.request_commit();
        }

        void _remove_temporary_data()
        {
            timer t { "validator::remove_temporary_data" };
            const auto &indexer = _cr.indexer();
            indexer::clean_up_ledger_data(indexer.indexers(), indexer.idx_dir());
        }

        void _apply_ledger_updates_fast()
        {
            _remove_temporary_data();
            std::vector<index::indexer_base *> idxrs {};
            for (const auto &[name, idxr]: _cr.indexer().indexers()) {
                if (!idxr->mergeable())
                    idxrs.emplace_back(idxr.get());
            }
            const auto target_offset = _cr.num_bytes();
            _next_tasks.clear();
            const auto state_start_offset = _state.end_offset();
            storage::replay_batch_t batch { _cr.sched() };
            std::optional<uint64_t> window_epoch;
            const auto apply_window = [&] {
                batch.drain(); // Indexer destructors must finish before consuming their files.
                _drain_validation(true);
            };
            if (state_start_offset < target_offset) {
                auto it = _cr.find_offset_it(state_start_offset);
                for (; it != _cr.chunks().end() && it->second.offset < target_offset; ++it) {
                    auto chunk = it->second;
                    const auto epoch = _cr.make_slot(chunk.first_slot).epoch();
                    if (window_epoch && *window_epoch != epoch) {
                        apply_window();
                    }
                    window_epoch = epoch;
                    batch.admit(chunk.data_size, chunk.compressed_size);
                    const auto raw_offset = chunk.offset;
                    const auto chunk_path = _cr.full_path(chunk.rel_path());
                    if (chunk.offset < state_start_offset) {
                        std::erase_if(chunk.blocks, [state_start_offset](const auto &b) { return b.end_offset() <= state_start_offset; });
                        if (chunk.blocks.empty() || chunk.blocks.front().offset != state_start_offset) [[unlikely]] {
                            throw error("snapshot does not end at a block boundary");
                        }
                        chunk.data_size -= state_start_offset - chunk.offset;
                        chunk.offset = state_start_offset;
                        chunk.first_slot = chunk.blocks.front().slot;
                        chunk.num_blocks = chunk.blocks.size();
                    }
                    for (const auto slot: { chunk.first_slot, chunk.last_block.slot }) {
                        const auto chunk_slot = _cr.make_slot(slot);
                        const auto [task_it, task_created] = _next_tasks.try_emplace(chunk_slot.epoch(), slot);
                        if (!task_created) {
                            task_it->second.slots.update(slot);
                        }
                    }
                    _next_tasks.at(_cr.make_slot(chunk.first_slot).epoch()).chunks.emplace_back(&it->second);
                    _cr.sched().submit("parse-fast", 100, [this, chunk = std::move(chunk), raw_offset, chunk_path, idxrs] {
                        indexer::chunk_indexer_list_t chunk_indexers {};
                        for (auto *idxr_ptr: idxrs)
                            chunk_indexers.emplace_back(idxr_ptr->make_chunk_indexer("update", chunk.offset));
                        const auto raw_data = zstd::read(chunk_path);
                        const auto replay_data = static_cast<buffer>(raw_data).subbuf(chunk.offset - raw_offset, chunk.data_size);
                        storage::block_reader_t reader { replay_data, chunk.offset, _cr.config() };
                        while (!reader.done()) {
                            const auto block = reader.next();
                            if (_mode == validation_mode::full || _replay_witnesses)
                                my_on_block_validate(*block);
                            chunk_indexers.index_block(block);
                        }
                    });
                }
            }
            apply_window();
        }

        void _drain_validation(const bool fast)
        {
            do {
                const auto before = _state.end_offset();
                {
                    mutex::unique_lock lk{ _next_task_mutex };
                    _schedule_validation(fast);
                }
                _cr.sched().process(true);
                if (_state.end_offset() == before && !_next_tasks.empty()) [[unlikely]]
                    throw error("ledger validation failed to advance");
            } while (!_next_tasks.empty());
            _prune_undo(!fast);
            _check_budget();
        }

        void _check_budget() const
        {
            if (_undo.bytes > _undo_limit && _undo.segments.size() > 1) [[unlikely]]
                throw error{"required ledger undo uses {} bytes, increase the {} byte undo budget", _undo.bytes, _undo_limit};
        }

        void _schedule_validation(const bool fast)
        {
            if (!_validation_failed && !_next_tasks.empty() && !_validation_running.exchange(true)) {
                const auto start = _state.end_offset();
                _cr.sched().submit(std::string{ validate_task }, 400, [this, fast] {
                    try {
                        mutex::unique_lock lk{ _next_task_mutex };
                        while (!_next_tasks.empty() && !_validation_failed) {
                            auto it = _next_tasks.begin();
                            const auto epoch = it->first;
                            auto &queued = it->second;
                            const auto chunks = std::span{ queued.chunks }.subspan(queued.next);
                            if (chunks.empty()) {
                                _next_tasks.erase(it);
                                continue;
                            }
                            uint64_t cost = 0;
                            auto end = chunks.begin();
                            for (; end != chunks.end(); ++end) {
                                const auto *chunk = *end;
                                if (end != chunks.begin() && chunk->first_slot > (*std::prev(end))->last_block.slot
                                        && (snapshot_policy::near_tip(chunk->blocks.back().height, _snapshot_tip_height,
                                                _cr.config().shelley_security_param)
                                            || !storage::chunk_work_policy_t::can_admit(cost, chunk->data_size, _undo_limit / 4)))
                                    break;
                                cost += chunk->data_size;
                            }
                            if (my_end_offset() < _state.end_offset()
                                    && !storage::chunk_work_policy_t::can_admit(_undo.bytes, cost, _undo_limit))
                                break;
                            epoch_work_t work{ queued.slots.min(), std::min(queued.slots.max(), (*std::prev(end))->last_block.slot) };
                            work.chunks.assign(chunks.begin(), end);
                            if (end == chunks.end()) {
                                _next_tasks.erase(it);
                            } else {
                                queued.next += work.chunks.size();
                                queued.slots = cardano::slot_range{ (*end)->first_slot, queued.slots.max() };
                            }
                            lk.unlock();
                            _prune_undo(!fast);
                            _check_budget();
                            _apply_ledger_state_updates_for_epoch(epoch, work, fast);
                            lk.lock();
                        }
                        _validation_running = false;
                    } catch (...) {
                        _validation_failed = true;
                        _validation_running = false;
                        throw;
                    }
                }, chunk_offset_t{ start });
            }
        }

        using block_list_t = std::vector<const storage::block_info *>;

        void _publish_valid(const block_list_t &blocks, const size_t start, const size_t end)
        {
            if (start < end) {
                const auto &first = *blocks.at(start);
                const auto &last = *blocks.at(end - 1);
                const auto valid = _state.add_subchain(subchain{ first.offset, last.end_offset() - first.offset,
                    end - start, end - start, first.slot, first.hash, last.slot, last.hash });
                if (valid && _cr.tx())
                    _cr.report_progress("validate", { valid->slot, valid->end_offset });
            }
        }

        template<typename indexer_t, typename item_t>
        void _gather_updates(std::vector<item_t> &updates, const std::string &name, const cardano::slot_range &slots, const uint64_t min_offset)
        {
            const auto &updated_chunks = dynamic_cast<indexer_t &>(*_cr.indexer().indexers().at(name)).chunks(slots);
            updates.clear();
            if (!updated_chunks.empty()) {
                for (const uint64_t chunk_id: updated_chunks) {
                    if (chunk_id >= min_offset) {
                        const auto chunk_path = fmt::format("{}.bin", _cr.indexer().indexers().at(name)->chunk_path("update", chunk_id));
                        std::vector<item_t> chunk_updates{};
                        zpp::load_zstd(chunk_updates, chunk_path);
                        for (auto &u: chunk_updates)
                            updates.emplace_back(std::move(u));
                    }
                }
                std::sort(updates.begin(), updates.end());
            }
        }

        void _load_utxo_updates(updates_t &updates, const uint64_t epoch, const uint64_t min_offset, const std::string &name, const index::chunk_list &updated_chunks)
        {
            index::chunk_list relevant_chunks {};
            for (const uint64_t c_id: updated_chunks) {
                if (c_id >= min_offset)
                    relevant_chunks.emplace_back(c_id);
            }
            if (!relevant_chunks.empty()) {
                turbo::timer t { fmt::format("validator epoch {} load utxo updates chunks: {}", epoch, relevant_chunks.size()), logger::level::trace };
                const std::string task_group = fmt::format("ledger-state:load-utxo-updates:epoch-{}", epoch);
                updates.utxos.resize(relevant_chunks.size());
                _cr.sched().wait_all(task_group, [&](const auto &, const auto &submit_f) {
                    for (size_t ci = 0; ci < relevant_chunks.size(); ++ci) {
                        const auto chunk_path = fmt::format("{}.bin", _cr.indexer().indexers().at(name)->chunk_path("update", relevant_chunks[ci]));
                        submit_f({ 1000, task_group, [ci, chunk_path, &updates] {
                            zpp::load_zstd(updates.utxos[ci], chunk_path);
                            std::filesystem::remove(chunk_path);
                        }});
                    }
                });
            }
        }

        void _apply_ledger_state_updates_for_epoch(const uint64_t epoch, const epoch_work_t &work, const bool fast)
        {
            const auto begin = _state.end_offset();
            const auto &slots = work.slots;
            const auto &last = work.chunks.back()->blocks.back();
            auto &segment = _undo.segments.emplace_back(begin, last.end_offset(), size_t{ 0 }, _full_validation,
                _trusted_shelley_authority_epoch, _certified_core_offset);
            try {
                updates_t updates{};
                authority_control_map controls{};
                const auto witnesses = _mode == validation_mode::full || _replay_witnesses;
                const auto prepare = [&] {
                    if (!begin || _state.epoch() < epoch) {
                        _advance_trusted_authority(epoch);
                        _record(_state.start_epoch(epoch));
                    }
                    _gather_updates<index::timed_update::indexer>(updates.timed, "timed-update", slots, begin);
                    controls = _authority_controls(updates.timed);
                    if (witnesses)
                        timed_update_list{}.swap(updates.timed);
                    return true;
                };
                if (witnesses) {
                    _witnesses.apply(work.chunks, _witness_from, {}, txwit::witness_type::all, prepare);
                    if (_witness_from && _witness_from->end_offset > begin)
                        _full_validation = false;
                } else {
                    prepare();
                    _gather_updates<index::block_fees::indexer>(updates.blocks, "block-fees", slots, begin);
                    const auto chunks = dynamic_cast<index::utxo::indexer &>(*_cr.indexer().indexers().at("utxo")).chunks(slots);
                    _load_utxo_updates(updates, epoch, begin, "utxo", chunks);
                    const auto scope = updates.blocks.size() == 1 ? update_scope_t::block
                        : _cr.make_slot(slots.min()).chunk_id() == _cr.make_slot(slots.max()).chunk_id()
                        ? update_scope_t::chunk : update_scope_t::epoch;
                    _record(_state.process_updates(scope, std::move(updates)));
                    _full_validation = false;
                }
                if (_state.end_offset() != segment.end || segment.end <= begin) [[unlikely]]
                    throw error{"ledger update ended at {}, expected {}", _state.end_offset(), segment.end};
                _certify_authority_controls(controls, epoch);
                segment.num_blocks = _process_vrf_update_chunks(begin, work, fast && !witnesses);
                _undo.account(segment);
            } catch (...) {
                _revert(segment);
                _undo.segments.pop_back();
                throw;
            }
            _applied_offset.store(segment.end, std::memory_order_release);
            if (!fast) {
                if (_undo.bytes >= _undo_limit - _undo_limit / 4)
                    _cr.request_commit();
                if (!_pending_commit_offset && std::chrono::steady_clock::now() - _last_snapshot_time >= snapshot_policy::catchup_interval)
                    request_commit();
                _request_commit_if_ready();
            }
        }

        void _validate_epoch_leaders(const uint64_t epoch, const std::shared_ptr<std::vector<index::vrf::item>> &vrf_updates_ptr,
            const std::shared_ptr<operating_pool_map> &pool_dist_ptr,
            const std::shared_ptr<cardano::shelley_delegate_schedule> &genesis_delegs_ptr, const rational_u64 decentralization,
            const cardano::protocol_version active_protocol_ver,
            const cardano::vrf_nonce &nonce_epoch, const cardano::vrf_nonce &uc_nonce, const cardano::vrf_nonce &uc_leader,
            size_t &next, const size_t end_idx)
        {
            timer t { fmt::format("validate_leaders for epoch {} block indices from {} to {}", epoch, next, end_idx), logger::level::trace };
            const auto active_era = active_protocol_ver.major >= 2 ? active_protocol_ver.era() : 0;
            for (; next < end_idx; ++next) {
                const auto &item = vrf_updates_ptr->at(next);
                if (active_protocol_ver.major >= 2 && item.era != active_era) [[unlikely]]
                    throw error{"block at slot {} has era {} but the active protocol version {} requires era {}",
                        item.slot, item.era, active_protocol_ver, active_era};
                if (_cr.config().shelley_network_id && active_protocol_ver.major >= 9
                        && item.protocol_ver.major > active_protocol_ver.major + 1) [[unlikely]]
                    throw error{"block at slot {} advertises protocol version {} above the allowed major version {}",
                        item.slot, item.protocol_ver, active_protocol_ver.major + 1};
                const auto vrf_input = cardano::vrf_make_input(item.slot, nonce_epoch);
                if (item.era < 6) {
                    const auto leader_input = cardano::vrf_make_seed(uc_leader, vrf_input);
                    if (!cardano::vrf03_verify(item.leader_result, item.vkey, item.leader_proof, leader_input)) [[unlikely]]
                        throw error{"leader VRF verification failed: epoch: {} slot {} era {}", epoch, item.slot, item.era};
                    const auto nonce_input = cardano::vrf_make_seed(uc_nonce, vrf_input);
                    if (!cardano::vrf03_verify(item.nonce_result, item.vkey, item.nonce_proof, nonce_input)) [[unlikely]]
                        throw error{"nonce VRF verification failed: epoch: {} slot {} era {}", epoch, item.slot, item.era};
                } else if (!cardano::vrf03_verify(item.leader_result, item.vkey, item.leader_proof, vrf_input)) [[unlikely]] {
                    throw error{"VRF verification failed: epoch: {} slot {} era {}", epoch, item.slot, item.era};
                }
                const auto &genesis_delegs = decentralization.numerator
                    ? genesis_delegs_ptr->at(item.slot) : genesis_delegs_ptr->initial;
                const auto overlay = _overlay_slot(epoch, item.slot, decentralization,
                    genesis_delegs, _cr.config());
                const auto vrf_hash = crypto::blake2b::digest<cardano::vrf_vkey>(item.vkey);
                if (overlay.reserved) {
                    if (!overlay.delegate) [[unlikely]]
                        throw error{"block at slot {} occupies an inactive overlay slot", item.slot};
                    if (item.pool_id != overlay.delegate->delegate || vrf_hash != overlay.delegate->vrf) [[unlikely]]
                        throw error{"block at slot {} is not issued by the scheduled genesis delegate", item.slot};
                } else {
                    const auto pool_it = pool_dist_ptr->find(item.pool_id);
                    if (pool_it == pool_dist_ptr->end()) [[unlikely]]
                        throw error{"epoch {} pool-stake distribution misses block-issuing pool id {}!", epoch, item.pool_id};
                    if (vrf_hash != pool_it->second.vrf_vkey) [[unlikely]]
                        throw error{"block at slot {} uses an unregistered VRF key", item.slot};
                    const auto &rel_stake = pool_it->second.rel_stake;
                    if (item.era < 6) {
                        if (!cardano::vrf_leader_is_eligible(item.leader_result,
                                _cr.config().shelley_active_slots_coeff, rel_stake)) [[unlikely]]
                            throw error{"Leader-eligibility check failed for block at slot {} issued by {}: leader_result: {} rel_stake: {}",
                                item.slot, item.pool_id, item.leader_result, rel_stake};
                    } else {
                        if (!cardano::vrf_leader_is_eligible(cardano::vrf_leader_value(item.leader_result),
                                _cr.config().shelley_active_slots_coeff, rel_stake)) [[unlikely]]
                            throw error{"era {} Leader-eligibility check failed for block at slot {} issued by {}: leader_result: {} rel_stake: {}",
                                item.era, item.slot, item.pool_id, item.leader_result, rel_stake};
                    }
                }
            }
        }

        size_t _process_vrf_update_chunks(const uint64_t epoch_min_offset, const epoch_work_t &work, const bool fast)
        {
            const auto epoch = _state.epoch();
            const auto blocks = std::make_shared<block_list_t>();
            for (const auto *chunk: work.chunks)
                for (const auto &block: chunk->blocks)
                    if (block.offset >= epoch_min_offset)
                        blocks->emplace_back(&block);
            if (blocks->empty() || blocks->front()->offset != epoch_min_offset) [[unlikely]]
                throw error("ledger segment does not start on a block boundary");
            const auto vrf_updates_ptr = std::make_shared<std::vector<index::vrf::item>>();
            if (blocks->front()->era >= 2)
                vrf_updates_ptr->reserve(blocks->size());
            _gather_updates<index::vrf::indexer>(*vrf_updates_ptr, "vrf", work.slots, epoch_min_offset);
            const auto checked = !fast && _validate_vrf && blocks->front()->era >= 2;
            if (blocks->front()->era >= 2 && vrf_updates_ptr->size() != blocks->size()) [[unlikely]]
                throw error("missing VRF updates for ledger segment");
            if (!vrf_updates_ptr->empty()) {
                _record(_state.vrf_process_updates(*vrf_updates_ptr));
                if (checked) {
                    const auto pool_dist_ptr = std::make_shared<operating_pool_map>(_state.pool_stake_dist());
                    const auto genesis_delegs_ptr = std::make_shared<cardano::shelley_delegate_schedule>(
                        _state.shelley_delegs_schedule());
                    const auto decentralization = _state.params().decentralization;
                    const auto active_protocol_ver = _state.params().protocol_ver;
                    const auto &nonce_epoch = _state.vrf_state().nonce_epoch();
                    const auto &uc_nonce = _state.vrf_state().uc_nonce();
                    const auto &uc_leader = _state.vrf_state().uc_leader();
                    static constexpr size_t batch_size = 250;
                    static const std::string task_name{validate_leaders_task};
                    for (size_t start = 0; start < vrf_updates_ptr->size(); start += batch_size) {
                        auto end = std::min(start + batch_size, vrf_updates_ptr->size());
                        _cr.sched().submit(task_name, -static_cast<int64_t>(epoch), [this, epoch, blocks, vrf_updates_ptr, pool_dist_ptr, genesis_delegs_ptr, decentralization, active_protocol_ver, nonce_epoch, uc_nonce, uc_leader, start, end] {
                            size_t next = start;
                            try {
                                _validate_epoch_leaders(epoch, vrf_updates_ptr, pool_dist_ptr, genesis_delegs_ptr,
                                    decentralization, active_protocol_ver, nonce_epoch, uc_nonce, uc_leader, next, end);
                            } catch (...) {
                                _validation_failed = true;
                                _publish_valid(*blocks, start, next);
                                throw;
                            }
                            _publish_valid(*blocks, start, end);
                        }, chunk_offset_t{ blocks->at(start)->offset });
                    }
                }
            }
            if (!checked)
                _publish_valid(*blocks, 0, blocks->size());
            return blocks->size();
        }
    };

    incremental::incremental(chunk_registry &cr, const storage::chunk_map &chunks, const bool validate_vrf,
            const std::optional<validation_mode> mode, const size_t max_undo_bytes)
        : _impl{ std::make_unique<impl>(cr, chunks, validate_vrf, mode, max_undo_bytes) }
    {
    }

    incremental::~incremental() =default;

    cardano::amount incremental::unspent_reward(const cardano::stake_ident &id) const
    {
        return _impl->unspent_reward(id);
    }

    cardano::optional_slot incremental::can_export(const cardano::optional_point &immutable_tip) const
    {
        return _impl->can_export(immutable_tip);
    }

    std::string incremental::node_export(const std::filesystem::path &ledger_dir, const cardano::optional_point &immutable_tip,
        const int prio_base, const cardano::ledger::node_format format) const
    {
        return _impl->node_export(ledger_dir, immutable_tip, prio_base, format);
    }

    void incremental::visit_exportable_state(const cardano::optional_point &tip, const bool exact, const export_visitor &visit) const
    {
        _impl->visit_exportable_state(tip, exact, visit);
    }

    cardano::optional_point incremental::core_tip() const
    {
        return _impl->core_tip();
    }

    const cardano::ledger::state &incremental::state() const
    {
        return _impl->state();
    }

    undo_window_t incremental::undo_window() const
    {
        return _impl->undo_window();
    }

    std::span<const snapshot> incremental::snapshots() const
    {
        return _impl->snapshots();
    }

    validation_mode incremental::validation(const validation_mode mode)
    {
        return _impl->validation(mode);
    }

    void incremental::request_commit()
    {
        _impl->request_commit();
    }

    void incremental::flush()
    {
        _impl->flush();
    }

    void incremental::recover()
    {
        _impl->recover();
    }

    std::optional<uint64_t> incremental::prepare_prefix_recovery()
    {
        return _impl->prepare_prefix_recovery();
    }

    void incremental::save_snapshot(const bool force)
    {
        _impl->save_snapshot(force);
    }

    void incremental::load_snapshot(cardano::ledger::state &st, const snapshot &snap) const
    {
        return _impl->load_snapshot(st, snap);
    }
}
