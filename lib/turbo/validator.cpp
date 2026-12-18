/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/mutex.hpp>
#include <boost/multiprecision/cpp_int.hpp>
#include <ranges>
#include <turbo/cardano/common/common.hpp>
#include <turbo/cardano/dijkstra/block.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/chunk-registry.hpp>
#include <turbo/storage/replay.hpp>
#include <turbo/index/updates.hpp>
#include <turbo/validator.hpp>
#include <turbo/validator-undo.hpp>
#include <turbo/txwit/validator.hpp>

namespace turbo::validator {
    using namespace cardano::ledger;

    struct overlay_slot {
        bool reserved = false;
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
            return { true, nullptr };
        const auto idx = position / asc_inv % delegs.size();
        const auto it = std::next(delegs.begin(), idx);
        return { true, &it->second };
    }

    snapshot snapshot::from_json(const json::value &j)
    {
        const auto &obj = j.as_object();
        if (json::value_to<uint64_t>(obj.at("formatVersion")) != metadata_version) [[unlikely]]
            throw error("unsupported ledger checkpoint version");
        snapshot snap {
            json::value_to<uint64_t>(obj.at("epoch")),
            json::value_to<uint64_t>(obj.at("endOffset")),
            json::value_to<uint64_t>(obj.at("lastSlot")),
            json::value_to<bool>(obj.at("exportable"))
        };
        if (!obj.at("blockHash").is_null())
            snap.block_hash = cardano::block_hash::from_hex(json::value_to<std::string>(obj.at("blockHash")));
        return snap;
    }

    snapshot::snapshot(const cardano::ledger::state &st)
        : snapshot { st.epoch(), st.end_offset(), st.last_slot(), st.exportable() }
    {
    }

    snapshot::snapshot(const uint64_t epoch_, const uint64_t end_offset_, const uint64_t last_slot_, const bool exportable_)
        : epoch { epoch_ }, end_offset { end_offset_ }, last_slot { last_slot_ }, exportable { exportable_ }
    {
    }

    json::object snapshot::to_json() const
    {
        return json::object {
            { "epoch", epoch },
            { "endOffset", end_offset },
            { "lastSlot", last_slot },
            { "exportable", exportable },
            { "formatVersion", metadata_version },
            { "blockHash", block_hash ? json::value(fmt::format("{}", *block_hash)) : json::value(nullptr) }
        };
    }

    bool snapshot::matches(const storage::chunk_map &chunks) const
    {
        return block_hash && storage::matches_block_boundary(chunks, end_offset, { last_slot, *block_hash });
    }

    struct incremental::impl {
        impl(chunk_registry &cr, const storage::chunk_map *checkpoint_chain)
        : _cr { cr },
            _validate_dir { chunk_registry::init_db_dir((_cr.data_dir() / "validate").string()) },
            _state_path { (_validate_dir / "state.json").string() },
            _state { _cr.config(), _cr.sched(), cardano::ledger::state::init_mode::empty },
            _witnesses { _cr, _state }
        {
            _witnesses.on_undo([this](auto &&undo) { _record(std::move(undo)); });
            _load_state(checkpoint_chain);
            if (!std::filesystem::exists(_state_path)) {
                _save_metadata(_state_path);
            }
            _cr.register_processor(_proc);
            logger::info("protocol magic: {} byron genesis: {}", _cr.config().byron_protocol_magic, _cr.config().byron_genesis_hash);
        }

        ~impl()
        {
            _cr.remove_processor(_proc);
        }

        void my_truncate(const cardano::optional_point &new_tip, const bool track)
        {
            const auto target = new_tip ? new_tip->end_offset : 0;
            if (track)
                _committed_snapshot = _snapshot;
            if (_tasks.failed() || _state.end_offset() > target) {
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
            return _state.valid_end_offset(std::min(_tasks.limit(), _applied_offset.load(std::memory_order_acquire)));
        }

        void my_start_tx()
        {
            _tasks.reset();
            _next_tasks.clear();
            _target = _cr.tx()->target;
            _snapshot_requested = false;
        }

        void flush()
        {
            if (_cr.num_bytes() > _state.end_offset() && _has_work())
                _drain_validation(false);
            if (const auto failure = _tasks.failure())
                std::rethrow_exception(failure);
            const auto valid = my_end_offset();
            if (valid != _state.end_offset() || valid != _cr.num_bytes()) [[unlikely]] {
                throw error{"validation reached offset {}, ledger {}, stored chain {}", valid, _state.end_offset(), _cr.num_bytes()};
            }
            _undo.prune(valid, _cr.config().shelley_security_param);
        }

        void prepare_checkpoint()
        {
            const bool checkpoint = _target && _target->final_snapshot
                ? (_target->end_offset ? _state.end_offset() >= _target->end_offset : _cr.max_slot() >= _target->slot)
                : !_snapshot && _committed_snapshot;
            _save_current_snapshot(checkpoint || _snapshot_requested);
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
            try {
                // Snapshot bytes are published before metadata; old files remain until
                // the registry reclaims them after this atomic metadata replacement.
                _save_current_snapshot(force);
                if (_snapshot != previous)
                    _save_metadata(_state_path);
            } catch (...) {
                if (_snapshot && _snapshot != previous)
                    _cr.remover().mark(_storage_path("ledger", _snapshot->end_offset));
                _snapshot = previous;
                for (const auto &snap: snapshots())
                    _cr.remover().unmark(_storage_path("ledger", snap.end_offset));
                throw;
            }
        }

        void request_commit()
        {
            _snapshot_requested = true;
            _cr.request_commit();
        }

        void recover()
        {
            const auto target_offset = _cr.num_bytes();
            const auto state_start_offset = _state.end_offset();
            if (state_start_offset >= target_offset)
                return;
            _next_tasks.clear();
            storage::replay_batch_t batch { _cr.sched() };
            size_t pending_chunks = 0;
            const auto apply_window = [&] {
                batch.drain();
                _drain_validation(true);
                pending_chunks = 0;
            };
            auto it = _cr.find_offset_it(state_start_offset);
            for (; it != _cr.chunks().end() && it->second.offset < target_offset; ++it) {
                const auto &chunk = it->second;
                const auto epoch = _cr.make_slot(chunk.first_slot).epoch();
                if (pending_chunks >= _tasks.max_parse_chunks() && (_next_tasks.size() > 1 || !_next_tasks.contains(epoch))) {
                    auto tail = _next_tasks.extract(epoch);
                    apply_window();
                    if (tail) {
                        pending_chunks = tail.mapped().chunks.size();
                        _next_tasks.insert(std::move(tail));
                    }
                }
                batch.admit(chunk.data_size, chunk.compressed_size);
                const auto offset = std::max(chunk.offset, state_start_offset);
                const auto first = std::ranges::lower_bound(chunk.blocks, offset, {}, &storage::block_info::offset);
                if (first == chunk.blocks.end() || first->offset != offset) [[unlikely]]
                    throw error("snapshot does not end at a block boundary");
                _next_tasks[epoch].chunks.emplace_back(&chunk);
                ++pending_chunks;
                const auto chunk_path = _cr.full_path(chunk.rel_path());
                _tasks.submit(offset, "parse-replay", 100, [this, &chunk, offset, chunk_path] {
                    index::chunk_updates updates;
                    const auto raw_data = zstd::read(chunk_path);
                    const auto replay_data = static_cast<buffer>(raw_data).subbuf(offset - chunk.offset, chunk.end_offset() - offset);
                    storage::block_reader_t reader { replay_data, offset, _cr.config() };
                    while (!reader.done()) {
                        const auto block = reader.next();
                        my_on_block_validate(*block);
                        updates.collect(block);
                    }
                    submit_updates(chunk, raw_data, std::move(updates));
                });
            }
            apply_window();
        }

        uint64_t validated_undo_offset() const
        {
            return _undo.boundary_at_or_before(_state.end_offset(), my_end_offset());
        }

        void my_rollback_tx()
        {
            _rewind(_cr.tx()->start_offset());
            _snapshot = std::exchange(_committed_snapshot, {});
            for (const auto &snap: snapshots())
                _cr.remover().unmark(_storage_path("ledger", snap.end_offset));
        }

        void my_commit_tx()
        {
            _committed_snapshot.reset();
            _pending_vrf.clear();
        }

        void my_on_epoch_update(const uint64_t epoch, const epoch_info &info)
        {
            if (_tasks.cancelled(info.chunks().front()->offset)) [[unlikely]]
                return;
            mutex::unique_lock lk { _next_task_mutex };
            auto &chunks = _next_tasks[epoch].chunks;
            chunks.insert(chunks.end(), info.chunks().begin(), info.chunks().end());
            _schedule_validation();
        }

        cardano::amount unspent_reward(const cardano::stake_ident &id) const
        {
            return _state.unspent_reward(id);
        }

        void submit_updates(const storage::chunk_info &chunk, const buffer data, index::chunk_updates &&updates)
        {
            _witnesses.cache(chunk.data_hash, data);
            if (!updates.leaders.empty()) {
                mutex::scoped_lock lk { _next_task_mutex };
                if (!_pending_vrf.try_emplace(chunk.offset, std::move(updates.leaders)).second) [[unlikely]]
                    throw error{"duplicate VRF updates at offset {}", chunk.offset};
            }
        }

#include <turbo/cardano/ledger/rules/chain/block.ipp>

        cardano::optional_point _export_point(const cardano::optional_point &tip) const
        {
            cardano::optional_point point;
            if (_snapshot && _snapshot->exportable && tip) {
                if (const auto offset = _undo.boundary_at_or_before(_snapshot->end_offset, tip->end_offset)) {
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
                for (auto &segment: std::views::reverse(saved.segments)) {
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
            return { _undo.begin_offset(_state.end_offset()), _undo.segments.size() };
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
            storage::chunk_cptr_list chunks{};
            size_t next = 0;
        };
        using epoch_task_map_t = std::map<uint64_t, epoch_work_t>;

        chunk_registry &_cr;
        validation_run &_tasks = _cr.validation_tasks();
        const std::filesystem::path _validate_dir;
        const std::string _state_path;
        cardano::ledger::state _state;
        txwit::processor _witnesses;
        std::atomic_uint64_t _applied_offset { 0 };
        std::atomic_bool _validation_running { false };
        mutable mutex::unique_lock::mutex_type _next_task_mutex alignas(mutex::alignment) {};
        epoch_task_map_t _next_tasks {};
        std::map<uint64_t, std::vector<index::vrf::item>> _pending_vrf;
        undo_history_t _undo{};
        std::optional<snapshot> _snapshot{}, _committed_snapshot{};
        optional_progress_point _target{};
        bool _snapshot_requested = false;
        chunk_processor _proc {
            .end_offset=[this] { return my_end_offset(); },
            .start_tx=[this] { my_start_tx(); },
            .rollback_tx=[this] { my_rollback_tx(); },
            .commit_tx=[this] { my_commit_tx(); },
            .truncate=[this](const auto &new_tip, const auto track) { my_truncate(new_tip, track); },
            .on_block_validate=[this](const auto &block) { my_on_block_validate(block); },
            .on_epoch_update=[this](const auto epoch, const auto &info) { my_on_epoch_update(epoch, info); },
            .stage_tx=[this] { my_stage_tx(); }
        };

        void _load_state(const storage::chunk_map *checkpoint_chain)
        {
            std::string known;
            if (checkpoint_chain && std::filesystem::exists(_state_path)) {
                try {
                    const auto metadata = json::load(_state_path);
                    const auto &entries = metadata.as_array();
                    if (!entries.empty()) {
                        const auto snap = snapshot::from_json(entries.back());
                        if (entries.size() != 1 || !snap.matches(*checkpoint_chain))
                            throw error("checkpoint does not match the stored chain");
                        const auto path = _storage_path("ledger", snap.end_offset);
                        if (!std::filesystem::is_regular_file(path))
                            throw error("missing ledger checkpoint");
                        _state.load_zpp(path, [&](buffer bytes) { _undo.load(bytes, snap.end_offset); });
                        if (_state.end_offset() != snap.end_offset || _state.last_slot() != snap.last_slot) [[unlikely]]
                            throw error("checkpoint does not match its recorded boundary");
                        if (_undo.begin_offset(snap.end_offset) && _undo.num_blocks < _cr.config().shelley_security_param) [[unlikely]]
                            throw error("incomplete checkpoint undo window");
                        _snapshot = snap;
                        known = path;
                        _cr.remover().unmark(path);
                    }
                } catch (const std::exception &ex) {
                    logger::warn("cannot use validator checkpoint, replaying stored blocks: {}", ex.what());
                    _undo.clear();
                    _save_metadata(_state_path);
                }
            }
            if (!_snapshot)
                _state.clear();
            for (const auto &entry: std::filesystem::directory_iterator(_validate_dir)) {
                const auto path = std::filesystem::weakly_canonical(entry.path()).string();
                if (entry.is_regular_file() && path != _state_path && path != known)
                    _cr.remover().mark(path);
            }
            _applied_offset.store(_state.end_offset(), std::memory_order_release);
            _validation_running = false;
            _tasks.reset();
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
            auto &segment = _undo.segments.back();
            try {
                _tasks.check(segment.begin);
                segment.records.emplace_back(std::move(undo));
            } catch (...) {
                _state.rollback(std::move(undo));
                throw;
            }
        }

        void _revert_last()
        {
            auto &segment = _undo.segments.back();
            segment.revert(_state);
            _undo.num_blocks -= segment.num_blocks;
            _undo.segments.pop_back();
        }

        void _rewind(const uint64_t target)
        {
            _tasks.reset();
            _validation_running = false;
            _next_tasks.clear();
            _pending_vrf.clear();
            if (target < _undo.begin_offset(_state.end_offset())) {
                logger::info("requested offset {} precedes retained undo, rebuilding from genesis", target);
                _undo.clear();
                _state.clear();
            }
            while (_state.end_offset() > target)
                _revert_last();
            _undo.pruned_through = 0;
            _state.set_subchains(_validated_prefix(_state.end_offset()));
            _applied_offset.store(_state.end_offset(), std::memory_order_release);
            _witnesses.reset();
        }

        std::optional<uint64_t> _tip_height() const
        {
            return _target ? _target->height : std::nullopt;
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
            const auto staging = _cr.tx().has_value();
            const auto path = staging ? _cr.stage_path(relative) : (_cr.data_dir() / relative).string();
            if (my_end_offset() != _state.end_offset()) [[unlikely]]
                throw error("cannot persist an unvalidated ledger tip");
            _state.save_zpp(path, [&] { return _undo.encode(staging ? &_tasks : nullptr); });
            snapshot latest { _state };
            latest.block_hash = _cr.find_block_by_offset(latest.end_offset - 1).hash;
            for (const auto &old: snapshots())
                _cr.remover().mark(_storage_path("ledger", old.end_offset));
            _cr.remover().unmark(path);
            _snapshot.emplace(std::move(latest));
        }

        void _save_current_snapshot(const bool force)
        {
            if (!force && _target && _target->final_snapshot)
                return;
            if (!_state.end_offset() || (_snapshot && _snapshot->end_offset == _state.end_offset()))
                return;
            const auto height = _cr.find_block_by_offset(_state.end_offset() - 1).height;
            const auto k = _cr.config().shelley_security_param;
            const auto latest_height = !_snapshot ? std::optional<uint64_t> {}
                : _cr.find_block_by_offset(_snapshot->end_offset - 1).height;
            if (!force && !snapshot_policy::due(height, _tip_height(), latest_height, k))
                return;
            const auto begin = _undo.begin_offset(_state.end_offset());
            if (begin && _undo.num_blocks < k) {
                // A shortened branch can need predecessors already pruned at the old tip.
                _rewind(0);
                recover();
            }
            _save_state_snapshot();
        }

        void _drain_validation(const bool replaying)
        {
            do {
                const auto before = my_end_offset();
                {
                    mutex::unique_lock lk{ _next_task_mutex };
                    _schedule_validation();
                }
                _cr.sched().process(true);
                if (my_end_offset() == before && _has_work()) [[unlikely]]
                    throw error("ledger validation failed to advance");
            } while (_has_work());
            if (const auto failure = _tasks.failure())
                std::rethrow_exception(failure);
            if (replaying)
                _undo.prune(my_end_offset(), _cr.config().shelley_security_param);
        }

        uint64_t _take_work(epoch_work_t &work)
        {
            const auto it = _next_tasks.begin();
            const auto epoch = it->first;
            auto &queued = it->second;
            const auto chunks = std::span{ queued.chunks }.subspan(queued.next);
            auto end = chunks.begin();
            for (; end != chunks.end(); ++end) {
                const auto *chunk = *end;
                if (end != chunks.begin() && chunk->first_slot > (*std::prev(end))->last_block.slot
                        && snapshot_policy::near_tip(chunk->blocks.back().height, _tip_height(),
                            _cr.config().shelley_security_param))
                    break;
            }
            const bool last = end == chunks.end();
            if (!queued.next && last)
                work = std::move(queued);
            else
                work.chunks.assign(chunks.begin(), end);
            if (last)
                _next_tasks.erase(it);
            else
                queued.next += work.chunks.size();
            return epoch;
        }

        bool _has_work() const
        {
            if (_next_tasks.empty())
                return false;
            const auto &work = _next_tasks.begin()->second;
            return !_tasks.cancelled(work.chunks[work.next]->offset);
        }

        void _schedule_validation()
        {
            if (!_has_work() || _validation_running.exchange(true))
                return;
            _cr.sched().submit(std::string{ validate_task }, 400, [this] {
                try {
                    mutex::unique_lock lk{ _next_task_mutex };
                    while (_has_work()) {
                        const auto valid = my_end_offset();
                        if (_undo.full(valid, _next_tasks.begin()->first))
                            break;
                        epoch_work_t work;
                        const auto epoch = _take_work(work);
                        lk.unlock();
                        _tasks.taken_through(work.chunks.back()->end_offset());
                        _undo.prune(valid, _cr.config().shelley_security_param);
                        _tasks.check(_state.end_offset());
                        _apply_ledger_state_updates_for_epoch(epoch, work);
                        lk.lock();
                    }
                    _validation_running = false;
                } catch (...) {
                    if (!_tasks.failed())
                        _tasks.fail(_applied_offset.load(std::memory_order_acquire));
                    _validation_running = false;
                    throw;
                }
            });
        }

        using block_list_t = std::vector<const storage::block_info *>;

        void _publish_segment(subchain chain)
        {
            const auto end = chain.end_offset();
            const auto valid = _state.add_subchain(std::move(chain));
            if (valid && valid->end_offset >= end && _cr.tx()) {
                _cr.report_progress("validate", { valid->slot, valid->end_offset });
                mutex::unique_lock lk{ _next_task_mutex };
                _schedule_validation();
            }
        }

        void _apply_ledger_state_updates_for_epoch(const uint64_t epoch, const epoch_work_t &work)
        {
            const auto begin = _state.end_offset();
            const auto &last = work.chunks.back()->blocks.back();
            auto &segment = _undo.segments.emplace_back(begin, last.end_offset(), size_t{ 0 }, epoch);
            try {
                const validation_group checks{ _tasks };
                _witnesses.apply_incremental(work.chunks, checks, [&] {
                    if (!begin || _state.epoch() < epoch)
                        _record(_state.start_epoch(epoch));
                });
                if (_state.end_offset() != segment.end || segment.end <= begin) [[unlikely]]
                    throw error{"ledger update ended at {}, expected {}", _state.end_offset(), segment.end};
                _tasks.check(begin);
                auto chain = _process_vrf_update_chunks(begin, work, checks);
                segment.num_blocks = chain.num_blocks;
                _undo.num_blocks += segment.num_blocks;
                checks.seal([this, chain=std::move(chain)]() mutable {
                    _publish_segment(std::move(chain));
                });
            } catch (...) {
                if (_tasks.limit() >= segment.end)
                    _tasks.fail(begin);
                _revert_last();
                throw;
            }
            _applied_offset.store(segment.end, std::memory_order_release);
        }

        void _validate_epoch_leaders(const uint64_t epoch, const block_list_t &blocks, const std::shared_ptr<std::vector<index::vrf::item>> &vrf_updates_ptr,
            const std::shared_ptr<operating_pool_map> &pool_dist_ptr,
            const std::shared_ptr<cardano::shelley_delegate_schedule> &genesis_delegs_ptr, const rational_u64 decentralization,
            const cardano::protocol_version active_protocol_ver,
            const cardano::vrf_nonce &nonce_epoch, const cardano::vrf_nonce &uc_nonce, const cardano::vrf_nonce &uc_leader,
            size_t &next, const size_t end_idx)
        {
            timer t { fmt::format("validate_leaders for epoch {} block indices from {} to {}", epoch, next, end_idx), logger::level::trace };
            const auto active_era = active_protocol_ver.major >= 2 ? active_protocol_ver.era() : 0;
            for (; next < end_idx; ++next) {
                if (_tasks.cancelled(blocks[next]->offset)) [[unlikely]]
                    return;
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

        subchain _process_vrf_update_chunks(const uint64_t epoch_min_offset, const epoch_work_t &work,
            const validation_group &checks)
        {
            const auto epoch = _state.epoch();
            const auto blocks = std::make_shared<block_list_t>();
            for (const auto *chunk: work.chunks)
                for (const auto &block: chunk->blocks)
                    if (block.offset >= epoch_min_offset)
                        blocks->emplace_back(&block);
            if (blocks->empty() || blocks->front()->offset != epoch_min_offset) [[unlikely]]
                throw error("ledger segment does not start on a block boundary");
            const auto &first = *blocks->front();
            const auto &last = *blocks->back();
            const subchain chain{ first.offset, last.end_offset() - first.offset,
                blocks->size(), blocks->size(), first.slot, first.hash, last.slot, last.hash };
            if (std::ranges::all_of(*blocks, [](const auto *block) { return block->era < 2; }))
                return chain;
            const auto vrf_updates_ptr = std::make_shared<std::vector<index::vrf::item>>();
            if (work.chunks.size() > 1)
                vrf_updates_ptr->reserve(blocks->size());
            for (const auto *chunk: work.chunks) {
                std::vector<index::vrf::item> items;
                {
                    mutex::scoped_lock lk { _next_task_mutex };
                    auto node = _pending_vrf.extract(chunk->offset);
                    if (node.empty()) [[unlikely]]
                        throw error{"missing VRF updates at offset {}", chunk->offset};
                    items = std::move(node.mapped());
                }
                if (work.chunks.size() == 1)
                    *vrf_updates_ptr = std::move(items);
                else
                    vrf_updates_ptr->insert(vrf_updates_ptr->end(), items.begin(), items.end());
            }
            if (vrf_updates_ptr->size() != blocks->size()) [[unlikely]]
                throw error("missing VRF updates for ledger segment");
            _record(_state.vrf_process_updates(*vrf_updates_ptr));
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
                const auto offset = blocks->at(start)->offset;
                _tasks.submit(offset, task_name, validation_priority(offset),
                    [this, epoch, blocks, vrf_updates_ptr, pool_dist_ptr, genesis_delegs_ptr, decentralization,
                        active_protocol_ver, nonce_epoch, uc_nonce, uc_leader, start, end, done=checks.add_check()] {
                    size_t next = start;
                    try {
                        _validate_epoch_leaders(epoch, *blocks, vrf_updates_ptr, pool_dist_ptr, genesis_delegs_ptr,
                            decentralization, active_protocol_ver, nonce_epoch, uc_nonce, uc_leader, next, end);
                        if (next == end)
                            done();
                    } catch (...) {
                        _tasks.fail(blocks->at(next == end ? start : next)->offset);
                        throw;
                    }
                });
            }
            return chain;
        }
    };

    incremental::incremental(chunk_registry &cr, const storage::chunk_map *checkpoint_chain)
        : _impl{ std::make_unique<impl>(cr, checkpoint_chain) }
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

    void incremental::submit_updates(const storage::chunk_info &chunk, const buffer data, index::chunk_updates &&updates)
    {
        _impl->submit_updates(chunk, data, std::move(updates));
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

    void incremental::request_commit()
    {
        _impl->request_commit();
    }

    void incremental::flush()
    {
        _impl->flush();
    }

    void incremental::prepare_checkpoint()
    {
        _impl->prepare_checkpoint();
    }

    void incremental::recover()
    {
        _impl->recover();
    }

    uint64_t incremental::validated_undo_offset() const
    {
        return _impl->validated_undo_offset();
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
