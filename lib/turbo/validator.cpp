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
#include <turbo/index/updates.hpp>
#include <turbo/validator.hpp>
#include <turbo/txwit/validator.hpp>
#include <turbo/common/scope-exit.hpp>
#include <turbo/zpp.hpp>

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
        snapshot snap {
            json::value_to<uint64_t>(obj.at("epoch")),
            json::value_to<uint64_t>(obj.at("endOffset")),
            json::value_to<uint64_t>(obj.at("lastSlot")),
            json::value_to<bool>(obj.at("exportable")),
            json::value_to<uint64_t>(obj.at("formatVersion"))
        };
        if (!obj.at("blockHash").is_null())
            snap.block_hash = cardano::block_hash::from_hex(json::value_to<std::string>(obj.at("blockHash")));
        snap.full_validation = json::value_to<bool>(obj.at("fullValidation"));
        return snap;
    }

    snapshot::snapshot(const cardano::ledger::state &st)
        : snapshot { st.epoch(), st.end_offset(), st.last_slot(), st.exportable() }
    {
    }

    snapshot::snapshot(const uint64_t epoch_, const uint64_t end_offset_, const uint64_t last_slot_,
            const bool exportable_, const uint64_t format_version_)
        : epoch { epoch_ }, end_offset { end_offset_ }, last_slot { last_slot_ },
        exportable { exportable_ }, format_version { format_version_ }
    {
    }

    json::object snapshot::to_json() const
    {
        return json::object {
            { "epoch", epoch },
            { "endOffset", end_offset },
            { "lastSlot", last_slot },
            { "exportable", exportable },
            { "fullValidation", full_validation },
            { "formatVersion", format_version },
            { "blockHash", block_hash ? json::value(fmt::format("{}", *block_hash)) : json::value(nullptr) }
        };
    }

    bool snapshot::matches(const storage::chunk_map &chunks) const
    {
        if (!end_offset || format_version != snapshot_format_version
                || !storage::matches_block_boundary(chunks, end_offset, last_slot))
            return false;
        if (!block_hash)
            return false;
        const auto chunk = chunks.lower_bound(end_offset - 1);
        const auto &blocks = chunk->second.blocks;
        const auto block = std::ranges::lower_bound(blocks, end_offset, {}, &storage::block_info::end_offset);
        return block != blocks.end() && block->hash == *block_hash;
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
        std::vector<undo_record_t> records{};

        static constexpr auto serialize(auto &archive, auto &v)
        {
            // Keep the version 13 undo layout readable across upgrades.
            std::optional<uint64_t> reserved_epoch;
            uint64_t reserved_offset = 0;
            return archive(v.begin, v.end, v.num_blocks, v.full, reserved_epoch, reserved_offset, v.records);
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
        impl(chunk_registry &cr, const storage::chunk_map &chunks, const bool validate_vrf, const validation_mode mode, size_t max_undo_bytes)
        : _cr { cr }, _validate_vrf { validate_vrf },
            _validate_dir { chunk_registry::init_db_dir((_cr.data_dir() / "validate").string()) },
            _state_path { (_validate_dir / "state.json").string() },
            _state { _cr.config(), _cr.sched(), cardano::ledger::state::init_mode::empty },
            _witnesses { _cr, _state }, _mode { mode }
        {
            _undo_limit = max_undo_bytes ? max_undo_bytes
                : std::max<size_t>(size_t{ 1 } << 30, storage::chunk_work_policy_t::default_budget(cr.sched().num_workers()));
            _witnesses.on_undo([this](auto &&undo) { _record(std::move(undo)); });
            _load_state(chunks);
            if (!std::filesystem::exists(_state_path)) {
                _save_metadata(_state_path);
            }
            _cr.register_processor(_proc);
            if (_mode == validation_mode::none)
                logger::warn("transaction witness validation is disabled");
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
            _snapshot_requested = false;
        }

        void flush()
        {
            if (_cr.num_bytes() > _state.end_offset())
                _drain_validation(false);
            _prune_undo();
            _check_budget();
            if (_validation_failed) [[unlikely]]
                throw error("cannot commit after a validation failure");
            if (my_end_offset() != _state.end_offset() || _state.end_offset() != _cr.num_bytes()) [[unlikely]] {
                throw error{"validation reached offset {}, ledger {}, stored chain {}",
                    my_end_offset(), _state.end_offset(), _cr.num_bytes()};
            }
        }

        void my_prepare_tx()
        {
            timer t { "validator::_prepare_tx" };
            const auto recovering = std::exchange(_replay_failed, false);
            flush();
            if (recovering || _snapshot_requested || (!_snapshot && _committed_snapshot))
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
            if (_state.end_offset()) {
                _snapshot_requested = true;
                _cr.request_commit();
            }
        }

        void recover()
        {
            if (_state.end_offset() < _cr.num_bytes())
                _apply_ledger_updates_fast();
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
        }

        void my_commit_tx()
        {
            _committed_snapshot.reset();
            _pending_vrf.clear();
        }

        void my_on_epoch_update(const uint64_t epoch, const epoch_info &info)
        {
            mutex::unique_lock lk { _next_task_mutex };
            auto &chunks = _next_tasks[epoch].chunks;
            chunks.insert(chunks.end(), info.chunks().begin(), info.chunks().end());
            _schedule_validation(false);
        }

        cardano::amount unspent_reward(const cardano::stake_ident &id) const
        {
            return _state.unspent_reward(id);
        }

        index::chunk_updates make_updates() const
        {
            index::chunk_updates updates;
            if (_mode == validation_mode::none)
                updates.ledger = std::make_unique<index::ledger_updates>();
            return updates;
        }

        void submit_updates(const storage::chunk_info &chunk, const buffer data, index::chunk_updates &&updates)
        {
            if (updates.ledger)
                zpp::save_zstd(_updates_path(chunk.offset), *updates.ledger);
            else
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
            storage::chunk_cptr_list chunks{};
            size_t next = 0;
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
        bool _replay_failed = false;
        std::atomic_uint64_t _applied_offset { 0 };
        std::atomic_bool _validation_running { false };
        std::atomic_bool _validation_failed { false };
        mutable mutex::unique_lock::mutex_type _next_task_mutex alignas(mutex::alignment) {};
        epoch_task_map_t _next_tasks {};
        std::map<uint64_t, std::vector<index::vrf::item>> _pending_vrf;
        size_t _undo_limit = 0;
        undo_history_t _undo{};
        std::optional<snapshot> _snapshot{}, _committed_snapshot{};
        std::chrono::steady_clock::time_point _committed_time{};
        std::optional<uint64_t> _snapshot_tip_height {};
        bool _final_snapshot = false;
        bool _snapshot_requested = false;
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
            .stage_tx=[this] { my_stage_tx(); }
        };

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
        }

        void _rewind(const uint64_t target)
        {
            _validation_failed = false;
            _validation_running = false;
            _next_tasks.clear();
            _pending_vrf.clear();
            if (target < _undo.begin_offset(_state.end_offset())) {
                logger::info("requested offset {} precedes retained undo, rebuilding from genesis", target);
                _undo = {};
                _state.clear();
                _full_validation = true;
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

        void _prune_undo()
        {
            const auto k = _cr.config().shelley_security_param;
            if (_undo.num_blocks > k)
                _undo.prune(my_end_offset(), k);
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
            snapshot latest { _state };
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
                const auto mode = _mode;
                if (_full_validation)
                    _mode = validation_mode::full;
                scope_exit reset { [&] { _mode = mode; } };
                _rewind(0);
                recover();
            }
            _save_state_snapshot();
            _last_snapshot_time = std::chrono::steady_clock::now();
        }

        std::string _updates_path(const uint64_t offset) const
        {
            const auto file = fmt::format("updates-{}.bin", offset);
            return _cr.tx() ? _cr.stage_path(std::filesystem::path { "validate" } / file) : (_validate_dir / file).string();
        }

        void _apply_ledger_updates_fast()
        {
            const auto target_offset = _cr.num_bytes();
            _next_tasks.clear();
            const auto state_start_offset = _state.end_offset();
            storage::replay_batch_t batch { _cr.sched() };
            std::optional<uint64_t> window_epoch;
            const auto apply_window = [&] {
                batch.drain();
                _drain_validation(true);
            };
            if (state_start_offset < target_offset) {
                auto it = _cr.find_offset_it(state_start_offset);
                for (; it != _cr.chunks().end() && it->second.offset < target_offset; ++it) {
                    const auto &chunk = it->second;
                    const auto epoch = _cr.make_slot(chunk.first_slot).epoch();
                    if (window_epoch && *window_epoch != epoch) {
                        apply_window();
                    }
                    window_epoch = epoch;
                    batch.admit(chunk.data_size, chunk.compressed_size);
                    const auto offset = std::max(chunk.offset, state_start_offset);
                    const auto first = std::ranges::lower_bound(chunk.blocks, offset, {}, &storage::block_info::offset);
                    if (first == chunk.blocks.end() || first->offset != offset) [[unlikely]]
                        throw error("snapshot does not end at a block boundary");
                    _next_tasks[epoch].chunks.emplace_back(&chunk);
                    const auto chunk_path = _cr.full_path(chunk.rel_path());
                    _cr.sched().submit("parse-fast", 100, [this, &chunk, offset, chunk_path] {
                        auto updates = make_updates();
                        const auto raw_data = zstd::read(chunk_path);
                        const auto replay_data = static_cast<buffer>(raw_data).subbuf(offset - chunk.offset, chunk.end_offset() - offset);
                        storage::block_reader_t reader { replay_data, offset, _cr.config() };
                        while (!reader.done()) {
                            const auto block = reader.next();
                            if (_mode == validation_mode::full)
                                my_on_block_validate(*block);
                            updates.collect(block);
                        }
                        submit_updates(chunk, raw_data, std::move(updates));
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
            _prune_undo();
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
                            epoch_work_t work;
                            work.chunks.assign(chunks.begin(), end);
                            if (end == chunks.end()) {
                                _next_tasks.erase(it);
                            } else {
                                queued.next += work.chunks.size();
                            }
                            lk.unlock();
                            _prune_undo();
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

        updates_t _load_updates(const epoch_work_t &work) const
        {
            std::vector<index::ledger_updates> parts(work.chunks.size());
            static const std::string group { "ledger-state:load-updates" };
            _cr.sched().wait_all(group, [&](const auto &, const auto &submit) {
                for (size_t i = 0; i < parts.size(); ++i) {
                    const auto path = _updates_path(work.chunks[i]->offset);
                    submit({ 1000, group, [&, i, path] {
                        zpp::load_zstd(parts[i], path);
                        auto &timed = parts[i].timed;
                        std::sort(timed.begin(), timed.end());
                        std::filesystem::remove(path);
                    } });
                }
            });
            updates_t updates;
            size_t blocks = 0, events = 0;
            for (const auto &part: parts) {
                blocks += part.blocks.size();
                events += part.timed.size();
            }
            updates.blocks.reserve(blocks);
            updates.timed.reserve(events);
            updates.utxos.reserve(parts.size());
            for (auto &part: parts) {
                updates.utxos.emplace_back(std::move(part.utxos));
                for (auto &item: part.blocks)
                    updates.blocks.emplace_back(std::move(item));
                for (auto &item: part.timed)
                    updates.timed.push_back({ std::move(item) });
            }
            return updates;
        }

        void _apply_ledger_state_updates_for_epoch(const uint64_t epoch, const epoch_work_t &work, const bool fast)
        {
            const auto begin = _state.end_offset();
            const auto &last = work.chunks.back()->blocks.back();
            auto &segment = _undo.segments.emplace_back(begin, last.end_offset(), size_t{ 0 }, _full_validation);
            try {
                const auto witnesses = _mode == validation_mode::full;
                const auto prepare = [&] {
                    if (!begin || _state.epoch() < epoch)
                        _record(_state.start_epoch(epoch));
                };
                if (witnesses) {
                    _witnesses.apply(work.chunks, {}, {}, txwit::witness_type::all, prepare);
                } else {
                    prepare();
                    auto updates = _load_updates(work);
                    const auto scope = updates.blocks.size() == 1 ? update_scope_t::block
                        : _cr.make_slot(work.chunks.front()->first_slot).chunk_id() == _cr.make_slot(last.slot).chunk_id()
                        ? update_scope_t::chunk : update_scope_t::epoch;
                    _record(_state.process_updates(scope, std::move(updates)));
                    _full_validation = false;
                }
                if (_state.end_offset() != segment.end || segment.end <= begin) [[unlikely]]
                    throw error{"ledger update ended at {}, expected {}", _state.end_offset(), segment.end};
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
                if (!_snapshot_requested && std::chrono::steady_clock::now() - _last_snapshot_time >= snapshot_policy::catchup_interval)
                    request_commit();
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
            if (blocks->front()->era >= 2) {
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
            }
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
            const validation_mode mode, const size_t max_undo_bytes)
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

    index::chunk_updates incremental::make_updates() const
    {
        return _impl->make_updates();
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
