/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Ledger.
// Included at namespace scope by lib/turbo/cardano/ledger/state.cpp.

    update_undo_t state::process_updates(const update_scope_t scope, updates_t &&updates, const update_options_t &options)
    {
        return _apply(scope, updates, [&] {
            const auto last = updates.blocks.empty() ? optional_slot{} : optional_slot{ updates.blocks.back().slot };
            if (options.track_blocks)
                for (const auto &block: updates.blocks)
                    track_era(block.era, block.slot);
            _state->_process_block_updates(std::move(updates.blocks), options.track_blocks);
            auto [collateral, refund] = _state->_process_timed_updates(std::move(updates.timed), options);
            if (last && options.track_blocks)
                _state->_tick(*last);
            const auto fees = options.validate ? options.validate(updates.utxos) : 0;
            _state->_process_utxo_updates(std::move(updates.utxos));
            _state->add_fees(fees);
            _state->finish_certificates();
            _state->_process_collateral_use(std::move(collateral));
            if (refund)
                _state->sub_fees(refund);
            if (options.run_pulser)
                _state->run_pulser_if_ready();
        }, {});
    }
