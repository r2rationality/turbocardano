/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <array>
#include <atomic>
#include <deque>
#include <future>
#include <iterator>
#include <mutex>
#include <turbo/cardano/ledger/rules/fees/environment.hpp>
#include <turbo/cardano/ledger/rules/deposits/change.hpp>
#include <turbo/cardano/ledger/rules/ledger/transaction.hpp>
#include <turbo/cardano/ledger/rules/utxow/requirements.hpp>
#include <turbo/cardano/ledger/rules/utxo/balance.hpp>
#include <turbo/cardano/ledger/rules/utxo/validation.hpp>
#include <turbo/cardano/ledger/rules/utxos/transition.hpp>
#include <turbo/cardano/ledger/rules/utxo/collateral.hpp>
#include <turbo/cardano/ledger/rules/utxos/phase2.hpp>
#include <turbo/cardano/ledger/rules/utxow/conway-validation.hpp>
#include <turbo/cardano/common/cert.hpp>
#include <turbo/cardano/common/common.hpp>
#include <turbo/cardano/common/native-script.hpp>
#include <turbo/cardano/babbage/block.hpp>
#include <turbo/cardano/dijkstra/transaction.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/ledger/rules/utxow/reference-native.hpp>
#include <turbo/cbor/zero2.hpp>
#include <turbo/index/block-fees.hpp>
#include <turbo/index/timed-update.hpp>
#include <turbo/math/big-int.hpp>
#include <turbo/common/scope-exit.hpp>
#include <turbo/plutus/context.hpp>
#include <turbo/plutus/costs-config.hpp>
#include <turbo/plutus/program-cache.hpp>
#include <turbo/txwit/preparation.hpp>
#include <turbo/txwit/reference-inputs.hpp>
#include <turbo/txwit/validator.hpp>

namespace turbo::txwit {
    using namespace cardano;
    using namespace cardano::ledger;
    using namespace plutus;

    static constexpr int tx_frame_zstd_level = 1;

    using byron_witness_t = std::variant<tx_wit_byron_vkey, tx_wit_byron_redeemer>;

    // A compact way to reference a transaction in the same batch
    // ZPP serialization does not support bit fields. Thus, the manual bit manipulations.
    struct tx_loc_t {
        tx_loc_t() =default;

        static constexpr auto serialize(auto &archive, auto &self)
        {
            return archive(self._val);
        }

        tx_loc_t(const uint8_t part_idx, const size_t tx_idx)
        {
            if (tx_idx > 0xFFFFFF) [[unlikely]]
                throw error("too many transactions in a batch partition");
            _val = (uint32_t { part_idx } << 24) | static_cast<uint32_t>(tx_idx);
        }

        uint8_t part_idx() const
        {
            return _val >> 24;
        }

        size_t tx_idx() const
        {
            return _val & 0xFFFFFF;
        }

        bool operator<(const tx_loc_t &o) const noexcept
        {
            return _val < o._val;
        }

        bool operator==(const tx_loc_t &o) const noexcept
        {
            return _val == o._val;
        }
    private:
        uint32_t _val = 0;
    };
    static_assert(sizeof(tx_loc_t) == 4);
}

namespace fmt {

    template<>
        struct formatter<turbo::txwit::bootstrap_signer_t>: formatter<int> {
        template<typename FormatContext>
        auto format(const turbo::txwit::bootstrap_signer_t &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return fmt::format_to(ctx.out(), "bootstrap {}", v.root_hash);
        }
    };

    template<>
        struct formatter<turbo::txwit::script_signer_t>: formatter<int> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return fmt::format_to(ctx.out(), "script {} {}", v.tag, v.hash);
        }
    };

    template<>
        struct formatter<turbo::txwit::vkey_signer_t>: formatter<int> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return fmt::format_to(ctx.out(), "vkey {}", v.hash);
        }
    };

    template<>
        struct formatter<turbo::txwit::required_signer_t>: formatter<int> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return std::visit([&](const auto &vv) -> decltype(ctx.out()) {
                return fmt::format_to(ctx.out(), "{}", vv);
            }, v.val);
        }
    };
}

namespace turbo::txwit {
    witness_type witness_type_from_str(const std::string_view s)
    {
        if (s == "all")
            return witness_type::all;
        if (s == "vkey")
            return witness_type::vkey;
        if (s == "script")
            return witness_type::script;
        throw error{"unsupported witness type: {}", s};
    }

    struct processor::impl {
        impl(const chunk_registry &cr, state &st, const error_handler_func &on_error)
            : _cr { cr }, _st { st }, _cfg { {}, {}, witness_type::all, on_error },
                _processor { cr, _cfg, st }, _completed_offset { st.end_offset() }
        {
        }

        void on_undo(undo_sink_t sink) { _cfg.on_undo = std::move(sink); }

        void reset()
        {
            mutex::scoped_lock lk { _cache_mutex };
            _cache.clear();
            _cache_bytes = 0;
            _direct.reset();
            _processor.refresh(true);
            _completed_offset = _st.end_offset();
        }

        uint64_t end_offset() const { return _completed_offset; }

        void cache(const block_hash &hash, const buffer bytes)
        {
            if (bytes.size() > witness_work_policy_t::direct_limit) {
                return;
            }
            mutex::scoped_lock lk { _cache_mutex };
            if (_cache_bytes + bytes.size() <= witness_work_policy_t::cache_limit) {
                const auto [it, inserted] = _cache.try_emplace(hash, bytes);
                if (inserted)
                    _cache_bytes += it->second.size();
            }
        }

        void apply(storage::chunk_cptr_list chunks, const optional_point &from,
            const optional_point &to, const witness_type type, const std::function<void()> &before_apply,
            const validation_mode mode, const uint32_t transaction_index_offset,
            const validator::validation_group *checks=nullptr)
        {
            if (checks && !_cfg.on_undo) [[unlikely]]
                throw error("deferred validation requires ledger undo");
            if (mode != validation_mode::transaction && transaction_index_offset)
                throw error { "transaction index offset requires transaction validation mode" };
            _cfg.intersection = from;
            _cfg.to = to;
            _cfg.typ = type;
            _cfg.mode = mode;
            _cfg.transaction_index_offset = transaction_index_offset;
            _cfg.replay_offset = mode == validation_mode::block ? _st.end_offset() : 0;
            const auto prepare_ledger = [&] {
                if (before_apply)
                    before_apply();
                // Epoch setup may have changed the protocol parameters during preparation.
                _processor.refresh();
            };
            std::ranges::sort(chunks, {}, &storage::chunk_info::offset);
            std::erase_if(chunks, [&](const auto *chunk) {
                return chunk->end_offset() <= _cfg.replay_offset || (to && chunk->offset >= to->end_offset);
            });
            if (chunks.empty()) {
                prepare_ledger();
                return;
            }
            if (chunks.size() == 1 && chunks.front()->data_size <= witness_work_policy_t::direct_limit
                    && chunks.front()->blocks.size() < preparation_partitions) {
                if (!_direct)
                    _direct = std::make_unique<batch_info>();
                _direct->reset();
                _prepare_direct(*chunks.front(), *_direct, checks);
                prepare_ledger();
                _apply(*_direct);
                return;
            }
            _direct.reset();
            progress_guard pg { "txwit" };
            auto *tasks = _cfg.on_undo ? &_cr.validation_tasks() : nullptr;
            std::vector<size_t> counts(chunks.size());
            const auto epoch = [&](size_t i) { return _cr.make_slot(chunks[i]->first_slot).epoch(); };
            for (size_t first = 0; first < chunks.size();) {
                const auto current = epoch(first);
                auto end = first + 1;
                while (end < chunks.size() && epoch(end) == current)
                    ++end;
                plan_preparation(std::span{ chunks }.subspan(first, end - first), std::span{ counts }.subspan(first, end - first));
                first = end;
            }
            std::deque<std::future<std::unique_ptr<batch_info>>> pending;
            scope_exit drain { [&] {
                for (auto &entry: pending)
                    if (entry.valid())
                        entry.wait();
            }};
            const auto workers = _cr.sched().num_workers();
            const auto preparation_limit = storage::chunk_work_policy_t::default_budget(workers);
            size_t next = 0, pending_bytes = 0;
            const auto replenish = [&] {
                while (next < chunks.size() && pending.size() < workers) {
                    const auto *chunk = chunks[next];
                    const auto begin = std::max(chunk->offset, _cfg.replay_offset);
                    if (tasks && tasks->cancelled(begin)) [[unlikely]]
                        break;
                    if (!storage::chunk_work_policy_t::can_admit(pending_bytes, chunk->data_size, preparation_limit))
                        break;
                    const auto bi = next++;
                    const auto finalize = next == chunks.size() || epoch(next) != epoch(bi);
                    auto job = std::make_shared<preparation_job>(tasks, begin, bi);
                    pending.emplace_back(job->result.get_future());
                    pending_bytes += chunk->data_size;
                    _schedule_preparation(job, [this, chunk, count=counts[bi], finalize, checks](const auto &work) {
                        _prepare_chunk(work, *chunk, count, finalize, checks);
                    });
                }
            };
            replenish();
            prepare_ledger();
            for (size_t i = 0; !pending.empty(); ++i) {
                if (tasks) {
                    pending.front().wait();
                    tasks->check(std::max(chunks[i]->offset, _cfg.replay_offset));
                }
                auto part = pending.front().get();
                _apply(*part);
                pending_bytes -= chunks[i]->data_size;
                pending.pop_front();
                part.reset();
                progress::get().update_inform("txwit", i + 1, chunks.size());
                replenish();
            }
            if (tasks && next < chunks.size())
                tasks->check(std::max(chunks[next]->offset, _cfg.replay_offset));
        }

        void apply_transactions(const block_container &block, const uint32_t transaction_index_offset)
        {
            const auto epoch = _cr.make_slot(block->slot()).epoch();
            if (epoch != _st.epoch())
                throw error { "transaction epoch {} differs from ledger epoch {}", epoch, _st.epoch() };
            _cfg.intersection.reset();
            _cfg.to.reset();
            _cfg.typ = witness_type::all;
            _cfg.mode = validation_mode::transaction;
            _cfg.transaction_index_offset = transaction_index_offset;
            _cfg.replay_offset = 0;
            if (!_direct)
                _direct = std::make_unique<batch_info>();
            _direct->reset();
            auto &part = *_direct;
            part.epoch = epoch;
            part.finalize_after_batch = false;
            _cfg.pre_aggregate_data(part, part.partitions, block);
            for (const auto *tx: block->txs())
                if (!tx->invalid() || block->era() == 7)
                    part.signatures.transactions.emplace_back(&block, tx);
            _finish_single(part);
            _processor.refresh();
            _apply(part);
        }
    private:
        // Batch maxima checked against the enacted protocol parameters.
        struct max_stats_t {
            std::optional<uint32_t> max_block_body_size {};
            std::optional<uint16_t> max_block_header_size {};
            std::optional<uint32_t> max_tx_size {};
        };

        struct event_source {
            tx_loc_t tx_loc {};
            bool has_tx_loc = false;
            bool apply = true;
        };

        struct timed_update_info_t: event_source {
            timed_update_t update {};
        };

        struct input_ref {
            tx_out_ref id;
            std::optional<uint32_t> local {};
            const tx_out_data *resolved = nullptr;

            static constexpr auto serialize(auto &archive, auto &self)
            {
                return archive(self.id, self.local);
            }
        };

        struct tx_context_t {
            tx_hash tx_id {};
            tx_loc_t tx_loc {};
            uint32_t ref_info_idx = 0; // chain-order reference join index, not tx_loc
            uint32_t tx_size = 0;
            uint64_t fee = 0;
            uint32_t slot = 0;
            uint8_t era = 0;
            bool reqires_genesis_delegs_quorum = false;
            bool phase2_valid = true;
            native_script::validity_interval interval {};
            cardano::ledger::rules::conway_validation conway {};
            std::optional<tx_output> collateral_return {};
            std::optional<uint64_t> total_collateral {};
            uint64_t collateral_fee = 0; // resolved stage-2 scratch
            rules::tx_balance balances {};
            std::vector<input_ref> inputs {}, ref_inputs {}, collateral_inputs {};
            std::vector<tx_out_data> local_outputs {};
            flat_set<script_hash> script_witnesses {};
            flat_set<script_hash> reference_scripts {}; // populated during UTxO resolution
            flat_set<required_signer_t> signers {};
            flat_set<required_signer_t> required_signers {};
            flat_set<script_hash> native_scripts {};
            flat_map<script_hash, std::optional<script_info>> native_script_refs {}; // filled in stage2 so does not need to be serialized
            std::vector<byron_witness_t> byron_signers {};
            std::optional<uint32_t> plutus_idx {};

            static constexpr auto serialize(auto &archive, auto &self)
            {
                return archive(self.tx_id, self.tx_loc, self.ref_info_idx, self.tx_size, self.fee, self.slot, self.era, self.reqires_genesis_delegs_quorum,
                    self.phase2_valid, self.interval, self.conway, self.collateral_return, self.total_collateral,
                    self.balances, self.inputs, self.ref_inputs, self.collateral_inputs, self.local_outputs, self.script_witnesses,
                    self.signers, self.required_signers,
                    self.native_scripts, self.byron_signers, self.plutus_idx);
            }

            void prepare_frame(std::span<tx_out_data_list> groups, size_t plutus_base, size_t ref_base)
            {
                if (plutus_idx)
                    *plutus_idx = numeric_cast<uint32_t>(plutus_base + *plutus_idx);
                if (era >= 7)
                    ref_info_idx = numeric_cast<uint32_t>(ref_base + ref_info_idx);
                const auto collect = [&](auto &refs) {
                    for (auto &ref: refs) {
                        if (!ref.local)
                            continue;
                        auto &outputs = groups[txo_map::partition_idx(ref.id) % groups.size()];
                        local_outputs.emplace_back(std::move(outputs[*ref.local]));
                        ref.local = numeric_cast<uint32_t>(local_outputs.size() - 1);
                    }
                };
                collect(inputs);
                collect(ref_inputs);
                collect(collateral_inputs);
            }

            stored_txo_list take_inputs(const std::vector<input_ref> &refs)
            {
                stored_txo_list result;
                result.reserve(refs.size());
                for (const auto &ref: refs) {
                    if (ref.local)
                        result.emplace_back(ref.id, std::move(local_outputs.at(*ref.local)));
                    else
                        result.emplace_back(ref.id, *ref.resolved);
                }
                return result;
            }

            static tx_context_t from_tx(const tx_loc_t &tx_loc, const tx_base &tx)
            {
                return {
                    .tx_id=tx.hash(),
                    .tx_loc=tx_loc,
                    .tx_size=numeric_cast<uint32_t>(tx.size()),
                    .fee=tx.block().era() > 1 ? tx.fee() : 0,
                    .slot=numeric_cast<uint32_t>(tx.block().slot()),
                    .era=numeric_cast<uint8_t>(tx.block().era()),
                    .phase2_valid=!tx.invalid(),
                    .interval={tx.validity_start(), tx.validity_end()}
                };
            }
        };

        using deposit_info_t = cardano::ledger::rules::deposit_change;

        struct ref_script_position_t {
            // Block height is the primary chain-order key; the transaction index
            // establishes order within a block without relying on slot uniqueness.
            uint32_t block_height = 0;
            uint32_t tx_idx = 0;

            bool operator==(const ref_script_position_t &) const =default;

            bool operator<(const ref_script_position_t &o) const
            {
                if (block_height != o.block_height)
                    return block_height < o.block_height;
                return tx_idx < o.tx_idx;
            }
        };

        struct ref_script_tx_info_t {
            tx_hash tx_id {};
            ref_script_position_t pos {};
            std::optional<tx_out_ref> regular_ref_overlap {};
        };

        struct ref_script_block_info_t {
            uint64_t slot = 0;
            uint32_t height = 0;
            uint32_t first_tx_idx = 0;
            uint32_t num_txs = 0;
            cardano::ledger::rules::block_budget budget {};
        };

        struct ref_script_use_t {
            tx_out_ref id {};
            uint32_t tx_info_idx = 0;
            bool count_script = true;
        };

        struct ref_script_production_t {
            tx_out_ref id {};
            ref_script_position_t pos {};
            uint32_t script_size = 0;

            bool operator<(const ref_script_production_t &o) const
            {
                if (id != o.id)
                    return id < o.id;
                return pos < o.pos;
            }
        };

        struct ref_script_consumption_t {
            tx_out_ref id {};
            ref_script_position_t pos {};

            bool operator<(const ref_script_consumption_t &o) const
            {
                if (id != o.id)
                    return id < o.id;
                return pos < o.pos;
            }
        };

        struct ref_script_partition_t {
            std::vector<ref_script_use_t> uses {};
            std::vector<ref_script_production_t> produced {};
            std::vector<ref_script_consumption_t> consumed {};
        };

        struct batch_storage {
            uint8_vector bytes {};
            std::vector<std::unique_ptr<block_container>> blocks {};
        };

        struct signature_inputs {
            std::vector<std::pair<const block_container *, const tx_base *>> transactions {};
            std::vector<std::pair<uint64_t, buffer>> raw_blocks {};
        };

        struct deferred_batch;

        enum class utxo_action: uint8_t { produce, reference, collateral, read, spend, spend_collateral };

        struct utxo_operation {
            tx_loc_t tx;
            uint32_t index;
            utxo_action action;

            bool collateral() const { return action == utxo_action::collateral || action == utxo_action::spend_collateral; }
            bool spends() const { return action == utxo_action::spend || action == utxo_action::spend_collateral; }

            std::vector<input_ref> &inputs(tx_context_t &ctx) const
            {
                if (collateral())
                    return ctx.collateral_inputs;
                return action == utxo_action::reference ? ctx.ref_inputs : ctx.inputs;
            }
        };

        struct tx_partition {
            std::vector<tx_context_t> txs;
            uint8_vector compressed;
            size_t plutus_base = 0, ref_base = 0;
        };

        struct preparation_data {
            static constexpr size_t num_parts = txo_map::num_parts;
            static_assert(num_parts == preparation_partitions);
            size_t first_part, end_part;
            std::vector<std::vector<utxo_operation>> operations;
            size_t ref_base = 0;
            stored_txo_list outputs;
            signature_inputs signatures {};
            std::vector<context::tx_view> plutus_txs {};
            block_update_list block_updates {};
            std::vector<timed_update_info_t> timed_updates {};
            std::vector<ref_script_block_info_t> ref_script_blocks {};
            std::vector<ref_script_tx_info_t> ref_script_txs {};
            std::vector<ref_script_partition_t> ref_script_parts;
            max_stats_t max_stats {};

            explicit preparation_data(size_t first=0, size_t end=num_parts, size_t groups=1):
                first_part{first}, end_part{end}, operations(groups) {}

            void add_input(tx_context_t &tx, const tx_out_ref &id, utxo_action action)
            {
                utxo_operation op{ tx.tx_loc, 0, action };
                auto &inputs = op.inputs(tx);
                op.index = numeric_cast<uint32_t>(inputs.size());
                operations[txo_map::partition_idx(id) % operations.size()].push_back(op);
                inputs.emplace_back(id);
            }

            void add_output(const tx_out_ref &id, const tx_out_data &data)
            {
                operations[txo_map::partition_idx(id) % operations.size()].push_back({
                    {}, numeric_cast<uint32_t>(outputs.size()), utxo_action::produce
                });
                outputs.emplace_back(id, data);
            }
        };

        struct batch_info: preparation_data {
            struct invalid_deposit_view {
                std::optional<tx_loc_t> tx {};
                std::map<stake_ident, cardano::ledger::rules::amount_sum> stake {}, drep {};
                std::map<pool_hash, bool> pools {};
            };
            batch_info() { ref_script_parts.resize(num_parts); }

            turbo::validator::validation_run *tasks = nullptr;
            uint64_t begin = 0;
            size_t epoch = 0;
            bool finalize_after_batch = false;
            batch_storage storage {};
            std::shared_ptr<deferred_batch> deferred {};
            txo_map utxos {};
            timed_update_list events;
            std::vector<event_source> event_sources;

            std::array<tx_partition, num_parts> partitions;
            // Stage-2 scratch data computed while applying the batch.
            invalid_deposit_view invalid_deposits {};
            std::map<tx_loc_t, deposit_info_t> tx_deposits {};
            std::vector<size_t> ref_script_sizes {};
            cardano::ledger::rules::amount_sum collateral_fees {};

            bool cancelled() const { return tasks && tasks->cancelled(begin); }
            void check() const { if (tasks) tasks->check(begin); }
            void fail() const { if (tasks) tasks->fail(begin); }

            void wait_all(scheduler &sched, const std::string &group, const auto &schedule) const
            {
                const auto run = [&](const scheduler::submit_func_t &submit) {
                    schedule([&](auto action) {
                        if (tasks)
                            tasks->submit_part(submit, begin, group, 2000, std::move(action));
                        else
                            submit({ 2000, group, std::move(action) });
                    });
                };
                if (sched.num_workers() < 4) [[unlikely]]
                    run([](scheduled_task task) { task.task(); });
                else
                    sched.wait_all(group, [&](const auto &, const auto &submit) { run(submit); });
                check();
            }

            void reset()
            {
                tasks = nullptr;
                operations.front().clear();
                outputs.clear();
                block_updates.clear();
                timed_updates.clear();
                events.clear();
                event_sources.clear();
                for (size_t pi = 0; pi < num_parts; ++pi) {
                    utxos.partition(pi).clear();
                    ref_script_parts[pi].uses.clear();
                    ref_script_parts[pi].produced.clear();
                    ref_script_parts[pi].consumed.clear();
                    partitions[pi].txs.clear();
                }
                ref_script_blocks.clear();
                ref_script_txs.clear();
                max_stats = {};
                invalid_deposits = {};
                tx_deposits.clear();
                ref_script_sizes.clear();
                collateral_fees = {};
                signatures.transactions.clear();
                signatures.raw_blocks.clear();
                plutus_txs.clear();
                storage.blocks.clear();
                storage.bytes.clear();
                deferred.reset();
            }
        };

        struct preparation_job {
            validator::validation_run *tasks;
            uint64_t begin;
            int64_t priority;
            std::promise<std::unique_ptr<batch_info>> result;
            std::unique_ptr<batch_info> part;
            std::vector<size_t> offsets;
            std::vector<preparation_data> ranges;
            std::vector<tx_out_data_list> local_outputs;
            std::atomic_size_t remaining = 0;
            std::once_flag failed;
            std::exception_ptr failure;

            preparation_job(validator::validation_run *run, uint64_t offset, size_t index):
                tasks{run}, begin{offset}, priority{399 - static_cast<int64_t>(std::min<size_t>(index, 199))} {}

            ~preparation_job()
            {
                // A failed job must drain all captures before the caller can release its configuration.
                if (failure)
                    result.set_exception(failure);
            }
        };

        struct validation_config_t {
            optional_point intersection;
            optional_point to;
            witness_type typ;
            const error_handler_func error_handler;
            undo_sink_t on_undo{};
            uint64_t replay_offset = 0;
            validation_mode mode = validation_mode::block;
            uint32_t transaction_index_offset = 0;

            template<typename T>
            static timed_update_info_t make_timed_update(const cert_loc_t &loc, T &&update,
                const tx_loc_t tx_loc={}, const bool has_tx_loc=false, const bool apply=true)
            {
                timed_update_info_t info {};
                info.update.loc = loc;
                info.update.update = std::forward<T>(update);
                info.tx_loc = tx_loc;
                info.has_tx_loc = has_tx_loc;
                info.apply = apply;
                return info;
            }

#include <turbo/cardano/ledger/rules/ledger/preprocess.ipp>

#include <turbo/cardano/ledger/rules/utxow/stage1.ipp>

#include <turbo/cardano/ledger/rules/utxos/stage2.ipp>
        };

        struct deferred_batch {
            uint64_t begin;
            validation_config_t cfg;
            std::shared_ptr<const costs::runtime_models> models;
            validator::validation_group work;
            std::function<void()> done;
            batch_storage storage;

            deferred_batch(const batch_info &part, const validation_config_t &config, const validator::validation_group &checks):
                begin{ part.begin },
                cfg{ config.intersection, config.to, config.typ, config.error_handler },
                work{ *part.tasks }, done{ checks.add_check() } {}

            void submit(std::string name, auto action) const
            {
                work.submit(begin, std::move(name), validator::validation_priority(begin), std::move(action));
            }
        };

        struct stage2_processor {
            stage2_processor(const chunk_registry &cr, const validation_config_t &cfg, state &st)
                : _cr { cr }, _cfg { cfg }, _st { st }
            {
                refresh();
            }

            void refresh(const bool force=false)
            {
                if (force || _environment_epoch != _st.epoch() || _environment_protocol != _st.params().protocol_ver) {
                    _refresh_protocol_environment();
                    _environment_epoch = _st.epoch();
                    _environment_protocol = _st.params().protocol_ver;
                }
            }

#include <turbo/cardano/ledger/rules/ledger/batch.ipp>

            static void check_block_signatures(const validation_config_t &cfg, const cardano::config &chain,
                uint64_t offset, buffer raw)
            {
                cbor::zero2::decoder dec{ raw };
                const block_container block{ offset, dec.read(), chain };
                for (const auto *tx: block->txs()) {
                    if (!tx->invalid() || block->era() == 7)
                        cfg.witnesses_ok_stage1(block, *tx);
                }
            }

        private:
            const chunk_registry &_cr;
            const validation_config_t &_cfg;
            state &_st;
            plutus_cost_models _cost_models_raw = _st.params().plutus_cost_models;
            std::shared_ptr<const costs::runtime_models> _cost_models =
                std::make_shared<const costs::runtime_models>(costs::ingest(_cost_models_raw));
            cardano::ledger::rules::language_view_cache _language_views = cardano::ledger::rules::make_language_views(_cost_models_raw);
            cardano::ledger::rules::fee_environment _fees { _st.params() };
            std::optional<uint64_t> _environment_epoch {};
            protocol_version _environment_protocol {};

            void _refresh_protocol_environment()
            {
                // Fee parameters can change without changing any cost model.
                _fees = cardano::ledger::rules::fee_environment { _st.params() };
                if (_st.params().plutus_cost_models != _cost_models_raw) {
                    _cost_models_raw = _st.params().plutus_cost_models;
                    _cost_models = std::make_shared<const costs::runtime_models>(costs::ingest(_cost_models_raw));
                    _language_views = cardano::ledger::rules::make_language_views(_cost_models_raw);
                }
            }

            void _apply_epoch_update(const batch_info &part)
            {
                if (part.epoch > _st.epoch()) {
                    if (part.epoch != _st.epoch() + 1) [[unlikely]]
                        throw error{"unexpected epoch: {} after: {}", part.epoch, _st.epoch()};
                    auto undo = _st.start_epoch(part.epoch);
                    if (_cfg.on_undo)
                        _cfg.on_undo(std::move(undo));
                    refresh();
                }
            }

#include <turbo/cardano/ledger/rules/deposits/observe.ipp>

#include <turbo/cardano/ledger/rules/utxo/reference-scripts.ipp>

#include <turbo/cardano/ledger/rules/utxow/context.ipp>

            void _validate_byron_tx_invariants(const batch_info &part, tx_context_t &tx) const
            {
                // In Byron the difference between the inputs and the outputs is the fee, so not check that
                size_t byron_input_idx = 0;
                for (const auto &input: tx.inputs) {
                    const auto b_addr = byron_addr::from_bytes(input.resolved->address_raw);
                    std::visit([&](const auto &w) {
                        using T = std::decay_t<decltype(w)>;
                        if constexpr (std::is_same_v<T, tx_wit_byron_vkey>) {
                            if (!b_addr.vkey_ok(w.vkey, 0)) [[unlikely]]
                                throw error{"epoch: {} slot: {} tx {} the byron witness #{} does not match the address: {}!",
                                    part.epoch, tx.slot, tx.tx_id, byron_input_idx, b_addr};
                        } else if constexpr (std::is_same_v<T, tx_wit_byron_redeemer>) {
                            if (!b_addr.vkey_ok(w.vkey, 2)) [[unlikely]]
                                throw error{"epoch: {} slot: {} tx {} the byron witness #{} does not match the address: {}!",
                                    part.epoch, tx.slot, tx.tx_id, byron_input_idx, b_addr};
                        } else {
                            throw error{"unsupported byron signer type: {}", typeid(T).name()};
                        }
                    }, tx.byron_signers.at(byron_input_idx));
                    ++byron_input_idx;
                }
            }

#include <turbo/cardano/ledger/rules/utxow/txwit.ipp>

#include <turbo/cardano/ledger/rules/utxo/txwit.ipp>

            static void _check_signatures(const signature_inputs &inputs, const validation_config_t &cfg,
                const cardano::config &chain, const validator::validation_run *run, uint64_t begin, size_t start, size_t end)
            {
                for (size_t i = start; i < end; ++i) {
                    if (run && run->cancelled(begin)) [[unlikely]]
                        break;
                    if (i < inputs.transactions.size()) {
                        const auto &[block, tx] = inputs.transactions[i];
                        cfg.witnesses_ok_stage1(*block, *tx);
                    } else {
                        const auto &[offset, raw] = inputs.raw_blocks[i - inputs.transactions.size()];
                        check_block_signatures(cfg, chain, offset, raw);
                    }
                }
            }

            void _validate_signatures(batch_info &part) const
            {
                const auto &inputs = part.signatures;
                const auto num_checks = inputs.transactions.size() + inputs.raw_blocks.size();
                if (!num_checks)
                    return;
                const auto tasks = 8 * _cr.sched().num_workers();
                const auto step = (num_checks - 1) / tasks + 1;
                part.wait_all(_cr.sched(), "validate-signatures", [&](const auto &submit) {
                    for (size_t start = 0; start < num_checks; start += step)
                        submit([&, start] {
                            _check_signatures(inputs, _cfg, _cr.config(), part.tasks, part.begin,
                                start, std::min(start + step, num_checks));
                        });
                });
                part.signatures.transactions.clear();
                part.signatures.raw_blocks.clear();
                if (part.storage.blocks.empty() && part.plutus_txs.empty())
                    uint8_vector{}.swap(part.storage.bytes);
            }

            static void _execute_plutus(const validation_config_t &cfg, context &ctx, bool expected_valid,
                const std::shared_ptr<program_cache> &programs)
            {
                ctx.prepare(programs);
                const auto &tx = ctx.tx();
                cfg.witnesses_ok_stage2(tx.block(), tx, ctx, expected_valid);
            }

            static void _submit_plutus(const std::shared_ptr<deferred_batch> &deferred,
                const std::shared_ptr<program_cache> &programs, std::shared_ptr<context> ctx, bool expected_valid)
            {
                deferred->submit("validate-plutus", [deferred, programs, ctx=std::move(ctx), expected_valid] {
                    ctx->cost_models(*deferred->models);
                    _execute_plutus(deferred->cfg, *ctx, expected_valid, programs);
                });
            }

            void _validate_witnesses(batch_info &part, const std::shared_ptr<deferred_batch> &deferred) const
            {
                static const std::string task_id { "resolve-inputs" };
                auto &sched = _cr.sched();
                std::array<cardano::ledger::rules::amount_sum, batch_info::num_parts> fees{};
                const auto programs = part.plutus_txs.size() > 1 ? std::make_shared<program_cache>() : nullptr;
                reference_inputs refs;
                part.wait_all(sched, task_id, [&](const auto &submit) {
                    for (size_t pi = 0; pi < batch_info::num_parts; ++pi) {
                        auto &partition = part.partitions[pi];
                        if (partition.compressed.empty() && partition.txs.empty())
                            continue;
                        submit([&, pi] {
                            cardano::ledger::rules::amount_sum collateral_fees {};
                            auto frame = std::move(partition.compressed);
                            auto decoded = frame.empty() ? std::vector<tx_context_t> {}
                                : zpp::deserialize<std::vector<tx_context_t>>(zstd::decompress(frame));
                            auto &txs = frame.empty() ? partition.txs : decoded;
                            for (auto &tx_ctx: txs) {
                                if (part.cancelled()) [[unlikely]]
                                    return;
                                auto plutus_ctx = _prep_plutus_ctx(part, tx_ctx, deferred ? &refs : nullptr);
                                _validate_tx_invariants(part, tx_ctx, plutus_ctx.get());
                                if (plutus_ctx) {
                                    if (tx_ctx.era == 7)
                                        plutus_ctx->set_script_purposes(std::move(tx_ctx.conway.credentials.purposes));
                                    if (deferred) {
                                        _submit_plutus(deferred, programs, std::move(plutus_ctx), tx_ctx.phase2_valid);
                                    } else {
                                        plutus_ctx->cost_models(*_cost_models);
                                        _execute_plutus(_cfg, *plutus_ctx, tx_ctx.phase2_valid, programs);
                                    }
                                }
                                if (!tx_ctx.phase2_valid)
                                    collateral_fees += tx_ctx.collateral_fee;
                            }
                            txs.clear();
                            fees[pi] = collateral_fees;
                        });
                    }
                });

                for (const auto &fee: fees)
                    part.collateral_fees += fee;
                if (deferred)
                    deferred->work.seal(std::move(deferred->done));
            }

#include <turbo/cardano/ledger/rules/block-body/limits.ipp>

#include <turbo/cardano/ledger/rules/ledger/validate.ipp>
        };

        struct witness_work_policy_t {
            static constexpr size_t direct_limit = 1U << 20;
            static constexpr size_t cache_limit = 4U << 20;
        };
        const chunk_registry &_cr;
        state &_st;
        validation_config_t _cfg;
        stage2_processor _processor;
        uint64_t _completed_offset = 0;
        std::unique_ptr<batch_info> _direct {};
        mutex::unique_lock::mutex_type _cache_mutex {};
        std::map<block_hash, uint8_vector> _cache {};
        size_t _cache_bytes = 0;

        void _apply(batch_info &part) try
        {
            part.check();
            _processor.apply_batch(std::move(part));
            _completed_offset = _st.end_offset();
        } catch (...) {
            part.fail();
            throw;
        }

        uint8_vector _read(const storage::chunk_info &chunk)
        {
            {
                mutex::scoped_lock lk { _cache_mutex };
                if (auto it = _cache.find(chunk.data_hash); it != _cache.end()) {
                    _cache_bytes -= it->second.size();
                    auto bytes = std::move(it->second);
                    _cache.erase(it);
                    return bytes;
                }
            }
            return zstd::read(_cr.full_path(chunk.rel_path()));
        }

        buffer _load_chunk(const storage::chunk_info &chunk, bool finalize, batch_info &part,
            const validator::validation_group *checks)
        {
            part.check();
            part.epoch = _cr.make_slot(chunk.first_slot).epoch();
            if (_cr.make_slot(chunk.last_block.slot).epoch() != part.epoch) [[unlikely]]
                throw error{"chunk at {} contains data from multiple epochs", chunk.offset};
            part.finalize_after_batch = finalize;
            if (checks)
                part.deferred = std::make_shared<deferred_batch>(part, _cfg, *checks);
            auto &storage = part.deferred ? part.deferred->storage : part.storage;
            storage.bytes = _read(chunk);
            if (storage.bytes.size() != chunk.data_size) [[unlikely]]
                throw error{"unexpected size of chunk at {}: {} instead of {}", chunk.offset, storage.bytes.size(), chunk.data_size};
            return storage.bytes;
        }

        void _prepare_direct(const storage::chunk_info &chunk, batch_info &part, const validator::validation_group *checks) try
        {
            part.tasks = _cfg.on_undo ? &_cr.validation_tasks() : nullptr;
            part.begin = std::max(chunk.offset, _cfg.replay_offset);
            const auto data = _load_chunk(chunk, true, part, checks);
            _prepare_blocks(part, part, chunk.offset, data, false);
            _finish_single(part);
        } catch (...) {
            part.fail();
            throw;
        }

        void _schedule_preparation(const std::shared_ptr<preparation_job> &job, auto action)
        {
            auto task = [job, action=std::move(action)] {
                try {
                    if (job->tasks)
                        job->tasks->check(job->begin);
                    action(job);
                } catch (...) {
                    std::call_once(job->failed, [&] {
                        job->failure = std::current_exception();
                        if (job->tasks)
                            job->tasks->fail(job->begin, job->failure);
                    });
                }
            };
            if (_cr.sched().num_workers() == 1)
                task();
            else if (auto *tasks = job->tasks)
                tasks->submit(job->begin, "txwit-prepare", job->priority, std::move(task));
            else
                _cr.sched().submit("txwit-prepare", job->priority, std::move(task));
        }

        // Keep one task on the current worker. Only the last finisher starts the next phase.
        void _parallel_prepare(const std::shared_ptr<preparation_job> &job, size_t count, auto action, auto finish)
        {
            job->remaining = count;
            const auto run = [action, finish](const auto &work, size_t i) {
                action(work, i);
                if (work->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
                    finish(work);
            };
            for (size_t i = 1; i < count; ++i)
                _schedule_preparation(job, [run, i](const auto &work) { run(work, i); });
            run(job, 0);
        }

        void _prepare_chunk(const std::shared_ptr<preparation_job> &job, const storage::chunk_info &chunk,
                size_t count, bool finalize, const validator::validation_group *checks)
        {
            job->part = std::make_unique<batch_info>();
            auto &part = *job->part;
            part.tasks = job->tasks;
            part.begin = job->begin;
            const auto data = _load_chunk(chunk, finalize, part, checks);
            if (count > 1)
                job->offsets = preparation_offsets(chunk, count);
            const auto groups = std::min(count, _cr.sched().num_workers());
            if (groups == 1) {
                _prepare_blocks(part, part, chunk.offset, data, true);
                _finish_single(part);
                _encode_frames(job, 1);
                return;
            }

            // Coalesce adjacent partitions on small pools. Each task owns disjoint transaction frames.
            const auto tasks = std::min(count, groups * 4);
            job->ranges.reserve(tasks);
            for (size_t i = 0; i < tasks; ++i)
                job->ranges.emplace_back(i * batch_info::num_parts / tasks, (i + 1) * batch_info::num_parts / tasks, groups);
            _parallel_prepare(job, tasks, [this, data, base=chunk.offset, count, tasks](const auto &work, size_t i) {
                const auto offset = work->offsets[i * count / tasks];
                const auto end = work->offsets[(i + 1) * count / tasks];
                _prepare_blocks(*work->part, work->ranges[i], base + offset, data.subbuf(offset, end - offset), true);
            }, [this, groups](const auto &work) { _finish_preparation(work, groups); });
        }

        void _prepare_blocks(batch_info &batch, preparation_data &part, uint64_t begin, buffer data, bool compress) const
        {
            const auto &cr = _cr;
            const auto &cfg = _cfg;
            const auto partitions = std::span{ batch.partitions }.subspan(part.first_part, part.end_part - part.first_part);
            auto &storage = batch.deferred ? batch.deferred->storage : batch.storage;
            cbor::zero2::decoder dec { data };
            while (!dec.done()) {
                auto &block_tuple = dec.read();
                const auto offset = begin + numeric_cast<uint64_t>(block_tuple.data_begin() - data.data());
                batch.check();
                if (offset < cfg.replay_offset || (cfg.to && offset >= cfg.to->end_offset)) {
                    static_cast<void>(block_tuple.data_raw());
                    continue;
                }
                const auto prepare = [&](const block_container &blk) {
                    const bool signatures = (cfg.typ == witness_type::all || cfg.typ == witness_type::vkey)
                        && (!cfg.intersection || offset >= cfg.intersection->end_offset) && !blk->txs().empty();
                    if (signatures && compress) {
                        if (batch.deferred) {
                            batch.deferred->submit("validate-signatures-async",
                                [owner=batch.deferred, &chain=cr.config(), offset, raw=blk.raw()] {
                                    stage2_processor::check_block_signatures(owner->cfg, chain, offset, raw);
                                });
                        } else {
                            part.signatures.raw_blocks.emplace_back(offset, blk.raw());
                        }
                    }
                    if (blk->era() > 0)
                        cfg.pre_aggregate_data(part, partitions, blk);
                    else
                        part.block_updates.emplace_back(blk->slot(), blk->issuer_hash(), 0, 0, blk.end_offset(), uint8_t{ 0 });
                    if (signatures && !compress) {
                        for (const auto *tx: blk->txs()) {
                            if (tx->invalid() && blk->era() != 7)
                                continue;
                            if (batch.deferred) {
                                batch.deferred->submit("validate-signatures-async",
                                    [owner=batch.deferred, block=&blk, tx] { owner->cfg.witnesses_ok_stage1(*block, *tx); });
                            } else {
                                part.signatures.transactions.emplace_back(&blk, tx);
                            }
                        }
                    }
                };
                if (compress) {
                    const block_container blk { offset, block_tuple, cr.config() };
                    prepare(blk);
                } else {
                    auto &blk = storage.blocks.emplace_back(std::make_unique<block_container>(offset, block_tuple, cr.config()));
                    prepare(*blk);
                }
            }
        }

        // Each hash partition has one writer. Replaying ranges in order preserves both
        // earlier outputs and the point at which a spend makes them unavailable.
        static void _resolve_local_inputs(batch_info &batch, preparation_data &range, size_t group,
                tx_out_data_list *group_outputs=nullptr)
        {
            for (const auto &op: range.operations[group]) {
                if (op.action == utxo_action::produce) {
                    auto &out = range.outputs[op.index];
                    auto &utxos = batch.utxos.partition(txo_map::partition_idx(out.id));
                    if (!utxos.try_emplace(out.id, std::move(out.data)).second) [[unlikely]]
                        throw error{"found a non-unique TXO in the same chunk {}", out.id};
                    continue;
                }
                auto &tx = batch.partitions[op.tx.part_idx()].txs[op.tx.tx_idx()];
                auto &input = op.inputs(tx)[op.index];
                auto &utxos = batch.utxos.partition(txo_map::partition_idx(input.id));
                auto it = utxos.end();
                if (op.spends()) {
                    const auto [pos, created] = utxos.try_emplace(input.id);
                    if (created)
                        continue;
                    it = pos;
                } else {
                    it = utxos.find(input.id);
                    if (it == utxos.end())
                        continue;
                }
                if (!it->second) [[unlikely]] {
                    if (op.collateral())
                        throw error("collateral refers to an already consumed output");
                    if (op.spends())
                        throw error{"found a non-unique TXO in the same chunk {}", input.id};
                    continue;
                }
                auto &local = group_outputs ? *group_outputs : tx.local_outputs;
                input.local = numeric_cast<uint32_t>(local.size());
                if (op.spends()) {
                    local.emplace_back(std::move(it->second));
                    utxos.erase(it);
                } else {
                    local.emplace_back(it->second);
                }
            }
        }

        static void _append(auto &dst, auto &src)
        {
            if (src.empty())
                return;
            if (!dst.capacity()) {
                dst = std::move(src);
            } else {
                auto items = std::move(src);
                dst.insert(dst.end(), std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
            }
        }

        static void _merge_range(batch_info &batch, preparation_data &range)
        {
            range.ref_base = batch.ref_script_txs.size();
            for (size_t pi = range.first_part; pi < range.end_part; ++pi) {
                batch.partitions[pi].plutus_base = batch.plutus_txs.size();
                batch.partitions[pi].ref_base = range.ref_base;
            }
            for (auto &block: range.ref_script_blocks)
                block.first_tx_idx = numeric_cast<uint32_t>(range.ref_base + block.first_tx_idx);
            _append(batch.ref_script_blocks, range.ref_script_blocks);
            _append(batch.ref_script_txs, range.ref_script_txs);
            _append(batch.signatures.raw_blocks, range.signatures.raw_blocks);
            _append(batch.plutus_txs, range.plutus_txs);
            _append(batch.block_updates, range.block_updates);
            auto &max = batch.max_stats;
            max.max_block_body_size = std::max(max.max_block_body_size, range.max_stats.max_block_body_size);
            max.max_block_header_size = std::max(max.max_block_header_size, range.max_stats.max_block_header_size);
            max.max_tx_size = std::max(max.max_tx_size, range.max_stats.max_tx_size);
        }

        static void _join_references(batch_info &batch, preparation_data &range, size_t group, size_t groups)
        {
            for (size_t pi = group; pi < range.ref_script_parts.size(); pi += groups) {
                auto &src = range.ref_script_parts[pi];
                auto &dst = batch.ref_script_parts[pi];
                for (auto &use: src.uses)
                    use.tx_info_idx = numeric_cast<uint32_t>(range.ref_base + use.tx_info_idx);
                _append(dst.uses, src.uses);
                _append(dst.produced, src.produced);
                _append(dst.consumed, src.consumed);
            }
        }

        void _finish_preparation(const std::shared_ptr<preparation_job> &job, size_t groups)
        {
            auto &part = *job->part;
            const auto reserve = [&](auto field) {
                size_t size = 0;
                for (const auto &range: job->ranges)
                    size += (range.*field).size();
                (part.*field).reserve(size);
            };
            reserve(&preparation_data::block_updates);
            reserve(&preparation_data::plutus_txs);
            reserve(&preparation_data::ref_script_blocks);
            reserve(&preparation_data::ref_script_txs);
            for (auto &range: job->ranges) {
                part.check();
                _merge_range(part, range);
            }
            job->local_outputs.resize(groups);
            _parallel_prepare(job, groups, [this, groups](const auto &work, size_t group) {
                auto &batch = *work->part;
                if (group == 0)
                    _prepare_updates(batch, work->ranges);
                tx_out_data_list local;
                for (auto &range: work->ranges) {
                    _resolve_local_inputs(batch, range, group, &local);
                    std::vector<utxo_operation>{}.swap(range.operations[group]);
                    _join_references(batch, range, group, groups);
                }
                work->local_outputs[group] = std::move(local);
                _sort_references(batch, group, groups);
            }, [this, groups](const auto &work) {
                work->ranges.clear();
                _encode_frames(work, groups);
            });
        }

        void _encode_frames(const std::shared_ptr<preparation_job> &job, size_t groups)
        {
            auto &part = *job->part;
            if (part.signatures.raw_blocks.empty() && part.plutus_txs.empty())
                uint8_vector{}.swap(part.storage.bytes);
            if (groups == 1) {
                stored_txo_list{}.swap(part.outputs);
                part.operations.clear();
                std::vector<timed_update_info_t>{}.swap(part.timed_updates);
            }
            _parallel_prepare(job, groups, [groups](const auto &work, size_t group) {
                auto &batch = *work->part;
                const auto end = (group + 1) * batch_info::num_parts / groups;
                for (size_t pi = group * batch_info::num_parts / groups; pi < end; ++pi) {
                    auto &partition = batch.partitions[pi];
                    if (partition.txs.empty())
                        continue;
                    batch.check();
                    if (groups > 1)
                        for (auto &tx: partition.txs)
                            tx.prepare_frame(work->local_outputs, partition.plutus_base, partition.ref_base);
                    partition.compressed = zstd::compress(zpp::serialize(partition.txs), tx_frame_zstd_level);
                    std::vector<tx_context_t>{}.swap(partition.txs);
                }
            }, [](const auto &work) {
                work->result.set_value(std::move(work->part));
            });
        }

        void _finish_single(batch_info &part) const
        {
            preparation_data &range = part;
            _resolve_local_inputs(part, range, 0);
            _prepare_updates(part, { &range, 1 });
            _sort_references(part, 0, 1);
        }

        void _prepare_updates(batch_info &part, std::span<preparation_data> ranges) const
        {
            if (!std::is_sorted(part.block_updates.begin(), part.block_updates.end()))
                std::sort(part.block_updates.begin(), part.block_updates.end());
            size_t count = 0;
            for (const auto &range: ranges)
                count += range.timed_updates.size();
            std::vector<timed_update_info_t *> order;
            order.reserve(count);
            for (auto &range: ranges)
                for (auto &item: range.timed_updates)
                    order.push_back(&item);
            const auto earlier = [](const auto *a, const auto *b) { return a->update < b->update; };
            if (!std::is_sorted(order.begin(), order.end(), earlier))
                std::sort(order.begin(), order.end(), earlier);
            part.events.reserve(count);
            part.event_sources.reserve(count);
            for (auto *item: order) {
                auto &event = part.events.emplace_back(std::move(item->update));
                event.loc.tx_idx = numeric_cast<uint32_t>(uint64_t{ event.loc.tx_idx } + _cfg.transaction_index_offset);
                part.event_sources.push_back(*item);
            }
        }

        static void _sort_references(batch_info &part, size_t group, size_t groups)
        {
            for (size_t pi = group; pi < part.ref_script_parts.size(); pi += groups) {
                auto &refs = part.ref_script_parts[pi];
                std::sort(refs.produced.begin(), refs.produced.end());
                std::sort(refs.consumed.begin(), refs.consumed.end());
            }
        }

    };

    processor::processor(const chunk_registry &cr, state &st, const error_handler_func &on_error)
        : _impl { std::make_unique<impl>(cr, st, on_error) }
    {
    }

    processor::~processor() =default;

    uint64_t processor::end_offset() const { return _impl->end_offset(); }

    void processor::on_undo(undo_sink_t sink) { _impl->on_undo(std::move(sink)); }

    void processor::apply_incremental(storage::chunk_cptr_list chunks, const validator::validation_group &checks,
        const std::function<void()> &before_apply)
    {
        _impl->apply(std::move(chunks), {}, {}, witness_type::all, before_apply, validation_mode::block, 0, &checks);
    }

    void processor::reset() { _impl->reset(); }

    void processor::cache(const block_hash &hash, const buffer bytes) { _impl->cache(hash, bytes); }

    void processor::apply_transactions(const block_container &block, const uint32_t transaction_index_offset)
    {
        _impl->apply_transactions(block, transaction_index_offset);
    }

    void processor::apply(storage::chunk_cptr_list chunks, const optional_point &from,
        const optional_point &to, const witness_type type, const std::function<void()> &before_apply,
        const validation_mode mode, const uint32_t transaction_index_offset)
    {
        _impl->apply(std::move(chunks), from, to, type, before_apply, mode, transaction_index_offset);
    }

    optional_point validate(const chunk_registry &cr, const optional_point &intersection, const optional_point &to,
        const witness_type typ, const error_handler_func &error_handler)
    {
        state st { cr.config(), cr.sched() };
        st.start_epoch(0);
        if (intersection) {
            const auto path = cr.data_dir() / "validate" / "state.json";
            if (std::filesystem::exists(path)) {
                const auto metadata = json::load(path.string());
                if (metadata.as_array().size() == 1) {
                    const auto snap = ::turbo::validator::snapshot::from_json(metadata.as_array().front());
                    if (snap.end_offset <= intersection->end_offset && snap.matches(cr.chunks())) {
                        st.load_zpp((cr.data_dir() / "validate" / fmt::format("ledger-{:013}.bin", snap.end_offset)).string());
                        if (st.end_offset() != snap.end_offset)
                            throw error("snapshot does not match its recorded offset");
                    }
                }
            }
        }
        storage::chunk_cptr_list chunks;
        if (st.end_offset() < cr.num_bytes())
            for (auto it = cr.find_offset_it(st.end_offset()); it != cr.chunks().end(); ++it) {
                if (to && it->second.offset >= to->end_offset)
                    break;
                chunks.emplace_back(&it->second);
            }
        processor proc { cr, st, error_handler };
        logger::run_log_errors([&] { proc.apply(std::move(chunks), intersection, to, typ); });
        logger::run_log_errors([&] { cr.sched().process(true); });
        return proc.end_offset() ? optional_point { cr.find_block_by_offset(proc.end_offset() - 1).point() } : optional_point {};
    }
}
