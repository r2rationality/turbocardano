#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/common/common.hpp>
#include <turbo/cardano/ledger/types.hpp>
#include <turbo/index/block-fees.hpp>
#include <turbo/index/timed-update.hpp>
#include <functional>
#include <memory>
#include <span>

namespace turbo::cardano::ledger {
    struct block_update_list: std::vector<index::block_fees::item> {
        using vector::vector;
    };

    struct utxo_update_list: std::vector<txo_map> {
        using vector::vector;
    };

    struct timed_update_t: index::timed_update::item {
    };

    struct timed_update_list: std::vector<timed_update_t> {
        using vector::vector;
    };

    struct updates_t {
        block_update_list blocks {};
        utxo_update_list utxos {};
        timed_update_list timed {};
    };

    struct update_options_t {
        bool track_blocks = true;
        bool run_pulser = true;
        std::function<bool(size_t, const timed_update_t &)> before_event{};
        std::function<uint64_t(utxo_update_list &)> validate{};
    };

    enum class update_scope_t { block, chunk, epoch };

    struct utxo_undo_partition_t {
        tx_out_ref_list del{};
        std::vector<std::pair<tx_out_ref, tx_out_data>> add{};
    };

    struct update_undo_t {
        update_undo_t(update_undo_t &&) noexcept;
        update_undo_t &operator=(update_undo_t &&) noexcept;
        ~update_undo_t();

        uint8_vector encode() const;
        static update_undo_t decode(buffer);
        update_scope_t scope() const;
        uint64_t epoch() const;
        uint64_t begin_offset() const;
        uint64_t end_offset() const;
        std::span<const utxo_undo_partition_t> utxos() const;
    private:
        friend struct state;
        explicit update_undo_t(std::unique_ptr<undo_data_t>);
        std::unique_ptr<undo_data_t> _data;
    };
}
