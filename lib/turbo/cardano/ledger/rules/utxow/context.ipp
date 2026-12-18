/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

// Audit: Ledger.Conway.Specification.Utxow.
// Included at class scope by lib/turbo/txwit/validator.cpp.

            std::shared_ptr<context> _prep_plutus_ctx(const batch_info &part, tx_context_t &tx,
                reference_inputs *refs) const
            {
                const auto &utxos = _st.utxos();
                const auto resolve_input = [&](input_ref &input) -> const tx_out_data & {
                    if (input.local) {
                        input.resolved = &tx.local_outputs.at(*input.local);
                    } else {
                        const auto it = utxos.find(input.id);
                        if (it == utxos.end()) [[unlikely]]
                            throw error{"tx {} references an unknown TXO {}!", tx.tx_id, input.id};
                        input.resolved = &it->second;
                    }
                    return *input.resolved;
                };
                // UTXOW reference scripts come from spending and reference inputs only.
                const auto observe_reference_script = [&](const auto &data, bool snapshot=false) {
                    if (data.script_ref) {
                        const auto &script = *data.script_ref;
                        // A shared ledger output's lazy hash cache cannot be populated by concurrent readers.
                        const auto hash = snapshot ? script.hash() : crypto::blake2b::digest<script_hash>(script.span());
                        if (tx.era == 7)
                            tx.conway.scripts.emplace(hash, script.type());
                        if (tx.era >= 7)
                            tx.reference_scripts.emplace(hash);
                        if (script.type() == script_type::native)
                            tx.native_script_refs.try_emplace(hash, script);
                    }
                };
                for (auto &input: tx.inputs) {
                    const auto &data = resolve_input(input);
                    if (tx.era > 1 && tx.era != 7)
                        tx.required_signers.emplace(redeemer_tag::spend, data.addr());
                    tx.balances.consume(data.coin, data.assets);
                    observe_reference_script(data);
                }
                shared_txo_list shared_refs;
                const bool share = refs && tx.plutus_idx;
                if (share)
                    shared_refs.reserve(tx.ref_inputs.size());
                for (auto &input: tx.ref_inputs) {
                    if (share) {
                        if (input.local) {
                            shared_refs.emplace_back(std::make_shared<const stored_txo>(input.id,
                                std::move(tx.local_outputs.at(*input.local))));
                        } else {
                            shared_refs.emplace_back(refs->get(input.id, [&]() -> const auto & { return resolve_input(input); }));
                        }
                        input.resolved = &shared_refs.back()->data;
                    } else {
                        resolve_input(input);
                    }
                    const auto &data = *input.resolved;
                    observe_reference_script(data, share);
                    if (tx.era == 7)
                        tx.conway.observe_output(data);
                }
                if (tx.era == 7) {
                    uint32_t index = 0;
                    for (const auto &input: tx.inputs)
                        tx.conway.observe_input(*input.resolved, index++);
                }
                cardano::ledger::rules::collateral_balance collateral {};
                for (auto &input: tx.collateral_inputs) {
                    const auto &data = resolve_input(input);
                    if (tx.era == 7)
                        tx.conway.credentials.observe_collateral(data.addr());
                    else
                        tx.required_signers.emplace(redeemer_tag::spend, data.addr());
                    if (tx.era == 7 && !tx.conway.redeemers.empty())
                        collateral.add(data);
                    // Collateral neither contributes consumed value nor supplies reference scripts.
                }
                if (tx.era == 7 && !tx.conway.redeemers.empty())
                    tx.collateral_fee = collateral.validate(tx.collateral_return, tx.total_collateral,
                        tx.fee, _st.params().max_collateral_pct);
                if (tx.plutus_idx) {
                    auto p_ctx = std::make_shared<context>(part.plutus_txs.at(*tx.plutus_idx), _cr.config());
                    p_ctx->protocol_ver(_st.params().protocol_ver);
                    if (share)
                        p_ctx->set_shared_inputs(tx.take_inputs(tx.inputs), std::move(shared_refs));
                    else
                        p_ctx->set_inputs(tx.take_inputs(tx.inputs), tx.take_inputs(tx.ref_inputs));
                    return p_ctx;
                }
                return nullptr;
            }
