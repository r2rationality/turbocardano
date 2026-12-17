#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/mutex.hpp>
#include <turbo/cardano/ledger/shelley.hpp>
#include <turbo/cardano/ledger/node-format.hpp>
#include <turbo/cardano/ledger/subchain.hpp>
#include <turbo/cardano/ledger/updates.hpp>
#include <turbo/common/format.hpp>

namespace turbo {
    struct scheduler;
}

namespace turbo::cardano::ledger {
    struct state {
        using init_mode = shelley::state_init_mode;

        explicit state(const cardano::config &cfg=cardano::config::get(), scheduler &sched=scheduler::get(), init_mode mode=init_mode::genesis);

        bool operator==(const state &o) const;
        void clear(init_mode mode=init_mode::genesis);

        void load_zpp(const std::string &path, const std::function<void(buffer)> &read_undo={});
        void save_zpp(const std::string &path, const std::function<uint8_vector()> &write_undo={}) const;
        cbor_encoder to_cbor(const point &tip, int prio=1000, node_format format=node_format::legacy);
        point deserialize_node(buffer data);
        point load_node(const std::string &path);
        void save_node(const std::string &path, const point &tip, int prio=1000, node_format format=node_format::legacy);

        [[nodiscard]] update_undo_t process_updates(update_scope_t, updates_t &&, const update_options_t &options={});
        [[nodiscard]] update_undo_t vrf_process_updates(const std::vector<index::vrf::item> &);
        void rollback(update_undo_t &&);
        std::vector<update_undo_t> advance_slot(uint64_t slot);

        optional_point add_subchain(subchain &&sc)
        {
            mutex::scoped_lock sc_lk { _subchains_mutex };
            _subchains.add(std::move(sc));
            return _subchains.max_valid_point();
        }

        uint64_t valid_end_offset() const
        {
            return valid_end_offset(_state->_end_offset);
        }

        uint64_t valid_end_offset(const uint64_t max_offset) const
        {
            mutex::scoped_lock lk { _subchains_mutex };
            return std::min(_subchains.valid_size(), max_offset);
        }

        subchain_list set_subchains(subchain_list &&new_sc)
        {
            mutex::scoped_lock lk{ _subchains_mutex };
            auto orig_sc = std::move(_subchains);
            _subchains = std::move(new_sc);
            return orig_sc;
        }

        const shelley_delegate_map &shelley_delegs() const
        {
            return _state->shelley_delegs();
        }

        const shelley_delegate_schedule &shelley_delegs_schedule() const
        {
            return _state->shelley_delegs_schedule();
        }

        update_undo_t start_epoch(std::optional<uint64_t> new_epoch={});

        // Accessors

        const shelley::vrf_state &vrf_state() const
        {
            return *_vrf_state;
        }

        const txo_map &utxos() const
        {
            return _state->_utxo;
        }

        const ptr_to_stake_map &pointers() const
        {
            return _state->_ptr_to_stake;
        }

        cardano::amount unspent_reward(const cardano::stake_ident &id) const
        {
            const auto acc_it = _state->_accounts.find(id);
            if (acc_it != _state->_accounts.end() && acc_it->second.ptr)
                return { acc_it->second.reward };
            return { 0 };
        }

        const era_list eras() const
        {
            era_list copy {};
            std::copy(_eras.begin(), _eras.end(), std::back_inserter(copy));
            return copy;
        }

        const operating_pool_map &pool_stake_dist() const
        {
            return _state->_operating_stake_dist;
        }

        const pool_info_map &pool_params_mark() const
        {
            return _state->_mark.pool_params;
        }

        const pool_info_map &pool_params() const
        {
            return _state->_active_pool_params;
        }

        const pool_info_map &pool_params_future() const
        {
            return _state->_future_pool_params;
        }

        uint64_t reserves() const
        {
            return _state->_reserves;
        }

        uint64_t treasury() const
        {
            return _state->_treasury;
        }

        const protocol_params &params() const
        {
            return _state->_params;
        }

        const protocol_params &prev_params() const
        {
            return _state->_params_prev;
        }

        cardano::slot last_slot() const
        {
            return cardano::slot::from_epoch(_state->_epoch, _state->_epoch_slot, _cfg);
        }

        uint64_t end_offset() const
        {
            return _state->_end_offset;
        }

        const flat_set<pool_hash> &pbft_pools() const
        {
            return _state->_pbft_pools;
        }

        uint64_t utxo_balance() const
        {
            return _state->utxo_balance();
        }

        bool exportable() const
        {
            return _state->_params.protocol_ver.major >= 2;
        }

        const stake_pointer_distribution stake_pointers() const
        {
            return _state->_stake_pointers;
        }

        uint64_t epoch() const
        {
            return _state->_epoch;
        }

        bool has_pool(const pool_hash &id) const
        {
            return _state->has_pool(id);
        }

        bool has_stake(const stake_ident &id) const
        {
            return _state->has_stake(id);
        }

        uint64_t stake_deposit(const stake_ident &id) const
        {
            return _state->_accounts.at(id).deposit;
        }

        bool has_drep(const credential_t &id) const
        {
            return _state->has_drep(id);
        }
        uint64_t drep_deposit(const credential_t &) const;
    private:
        // non-serializable members:
        const cardano::config &_cfg;
        scheduler &_sched;
        uint64_t _undo_tip = 0;

        mutable mutex::unique_lock::mutex_type _subchains_mutex alignas(mutex::alignment) {};
        subchain_list _subchains{};
        /// implementation-specific fields
        era_list _eras {};
        std::unique_ptr<shelley::state> _state;
        std::unique_ptr<shelley::vrf_state> _vrf_state;

        void track_era(uint64_t era, uint64_t slot);
        void _start_epoch(std::optional<uint64_t>);
        struct undo_options_t {
            bool boundary = false;
            const std::vector<index::vrf::item> *vrf = nullptr;
            uint64_t tick = 0;
            bool complete_pulsers = false;
        };
        update_undo_t _apply(update_scope_t, const updates_t &, const std::function<void()> &, undo_options_t);
        void _restore(undo_data_t &);
        void _deserialize_node_ledger_state(cbor::zero2::value &);
        point _deserialize_node_vrf_state(cbor::zero2::value &);
        void _serialize_node_state(cbor_encoder &ser, const point &tip, node_format) const;
        void _serialize_node_vrf_state(cbor_encoder &ser, const point &tip, node_format format) const;
        void _transition_ledger_era(uint64_t from_era, uint64_t to_era);
        void _transition_vrf_era(uint64_t from_era, uint64_t to_era);
        void _transition_era(uint64_t from_era, uint64_t to_era);
    };
}

namespace fmt {
    template<>
    struct formatter<turbo::cardano::ledger::reward_update>: formatter<uint64_t> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return fmt::format_to(ctx.out(), "reward_update(type: {} pool_id: {} amount: {})", v.type, v.pool_id, v.amount);
        }
    };

    template<>
    struct formatter<turbo::cardano::ledger::operating_pool_info>: formatter<uint64_t> {
        template<typename FormatContext>
        auto format(const auto &v, FormatContext &ctx) const -> decltype(ctx.out()) {
            return fmt::format_to(ctx.out(), "rel_stake: {} vrf: {}", v.rel_stake, v.vrf_vkey);
        }
    };
}
