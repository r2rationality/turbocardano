/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Ledger.
// Included at class scope by lib/turbo/txwit/validator.cpp.

            void apply_batch(batch_info &&part)
            {
                const bool track = _cfg.mode == validation_mode::block;
                if (track)
                    _apply_epoch_update(part);
                const auto deferred = std::move(part.deferred);
                if (deferred)
                    deferred->models = _cost_models;
                else
                    _validate_signatures(part);
                updates_t updates{};
                updates.blocks = std::move(part.block_updates);
                updates.timed = std::move(part.events);
                const auto scope = updates.blocks.size() == 1 ? update_scope_t::block
                    : !updates.blocks.empty() && _cr.make_slot(updates.blocks.front().slot).chunk_id()
                        == _cr.make_slot(updates.blocks.back().slot).chunk_id()
                    ? update_scope_t::chunk : update_scope_t::epoch;
                auto undo = _st.process_updates(scope, std::move(updates), {
                    .track_blocks=track,
                    .run_pulser=track && part.finalize_after_batch,
                    .before_event=[&](size_t i, const timed_update_t &event) {
                        const auto &item = part.event_sources[i];
                        _observe_deposit_effects(part, item, event);
                        return item.apply;
                    },
                    .validate=[&](utxo_update_list &utxos) {
                        _validate_witnesses_and_invariants(part, deferred);
                        if (part.collateral_fees.high) [[unlikely]]
                            throw error("collateral fees exceed the coin representation");
                        utxos.emplace_back(std::move(part.utxos));
                        return part.collateral_fees.low;
                    }
                });
                if (_cfg.on_undo)
                    _cfg.on_undo(std::move(undo));
                part.plutus_txs.clear();
                part.storage.blocks.clear();
                part.storage.bytes.clear();
            }
