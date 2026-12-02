/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/ledger/babbage.hpp>
#include <turbo/cardano/ledger/conway.hpp>
#include <turbo/cardano/ledger/dijkstra.hpp>
#include <turbo/cardano/ledger/state.hpp>
#include <turbo/cardano/ledger/node-snapshot.hpp>
#include <turbo/cardano/ledger/updates.hpp>
#include <turbo/common/progress.hpp>
#include <turbo/common/scheduler.hpp>
#include <turbo/common/timer.hpp>
#include <turbo/crypto/crc32.hpp>
#include <turbo/zpp.hpp>

// Disable a windows macro
#ifdef small
#   undef small
#endif

namespace turbo::cardano::ledger {
    void state::advance_slot(const uint64_t target)
    {
        if (_state->_params.protocol_ver.major < 2 || target < last_slot())
            throw error { "cannot advance ledger slot from {} to {}", last_slot(), target };
        const auto tick_at = [&](const uint64_t epoch_slot) {
            _state->_epoch_slot = epoch_slot;
            _state->_tick(slot::from_epoch(_state->_epoch, epoch_slot, _cfg));
            _state->run_pulser_if_ready();
        };
        for (;;) {
            const uint64_t epoch_start = slot::from_epoch(_state->_epoch, _cfg);
            const auto epoch_slot = std::min(target - epoch_start, _cfg.shelley_epoch_length - 1);
            for (const auto checkpoint: {_cfg.shelley_randomness_stabilization_window + 1, _cfg.shelley_rewards_ready_slot}) {
                if (_state->_epoch_slot < checkpoint && checkpoint < epoch_slot)
                    tick_at(checkpoint);
            }
            tick_at(epoch_slot);
            if (target - epoch_start < _cfg.shelley_epoch_length)
                return;
            start_epoch(_state->_epoch + 1);
        }
    }

    uint64_t state::drep_deposit(const credential_t &id) const
    {
        const auto *conway_state = dynamic_cast<const conway::state *>(_state.get());
        if (!conway_state)
            return 0;
        const auto it = conway_state->drep_state().find(id);
        return it == conway_state->drep_state().end() ? 0 : it->second.deposited;
    }
    state::state(const cardano::config &cfg, scheduler &sched, const init_mode mode):
        _cfg{cfg}, _sched{sched}
    {
        clear(mode);
    }

    point state::_deserialize_node_vrf_state(cbor::zero2::value &v)
    {
        auto &it = v.array();
        const auto tip = point::from_cbor(it.read().at(0).at(1));
        {
            auto &forks = it.read();
            auto &it2 = forks.array();
            if (forks.indefinite()) [[unlikely]]
                throw error("forks must be encoded as a non-indefinite CBOR array!");
            const auto num_forks = forks.special_uint();
            for (size_t era = 1; !it2.done(); ++era) {
                auto &fork = it2.read();
                if (era == num_forks) {
                    _transition_vrf_era(0, era);
                    _vrf_state->from_cbor(fork.at(1));
                }
            }
        }
        return tip;
    }

    void state::_deserialize_node_ledger_state(cbor::zero2::value &v)
    {
        auto &it = v.array_sized();
        const auto num_forks = v.special_uint();

        for (size_t era = 1; !it.done(); ++era) {
            auto &fork = it.read();
            _transition_ledger_era(_eras.size(), era);
            if (era == num_forks) {
                auto &fork_it = fork.array();
                _eras.emplace_back(fork_it.read().at(1).uint());
                _state->from_cbor(fork_it.read().at(1));
                return;
            } else {
                const auto next_era_slot = fork.at(0).at(1).uint();
                _eras.emplace_back(next_era_slot ? next_era_slot : 0);
            }
        }
        throw error("empty ledger state!");
    }

    point state::deserialize_node(const buffer data)
    {
        clear(init_mode::empty);
        auto item = cbor::zero2::parse(data);
        const auto tip = decode_versioned(item.get(), [&](auto &v) {
            auto &it = v.array();
            _deserialize_node_ledger_state(it.read());
            return _deserialize_node_vrf_state(it.read());
        });
        return tip;
    }

    point state::load_node(const std::string &path)
    {
        const auto buf = file::read(path);
        return deserialize_node(buf);
    }

    void state::save_node(const std::string &path, const point &tip, const int prio, const node_format format)
    {
        if (format == node_format::v11_1_3 && std::filesystem::exists(path))
            throw error{"snapshot output already exists: {}", path};
        const auto ser = to_cbor(tip, prio, format);
        timer t { "write the serialized node state to a file", logger::level::info };
        if (format == node_format::legacy) {
            ser.save(path, false);
        } else {
            const std::filesystem::path dir { path };
            // Preserve an earlier diagnostic artifact until explicitly removed.
            if (!std::filesystem::create_directory(dir))
                throw error{"snapshot output already exists: {}", path};
            file::write_stream out { (dir / "state").string(), 1024 * 1024 };
            CRC32 crc;
            ser.for_each_buffer([&](const buffer b) {
                out.write(b);
                crc.add(b.data(), b.size());
            });
            out.close();
            uint32_t state_crc;
            crc.getHash(&state_crc);
            const auto tables_crc = node_snapshot::write_tables(dir / "tables", utxos());
            node_snapshot::write_meta(dir, state_crc, tables_crc);
        }
        progress::get().update("ledger-export", 1, 1);
    }

    void state::load_zpp(const std::string &path)
    {
        clear(init_mode::empty);
        try {
            parallel_decoder dec { path };
            zpp::deserialize(_subchains, dec.at(0));
            dec.add([&](const auto) {
                // do nothing as the field has been already decoded above
            });
            zpp::deserialize(_eras, dec.at(1));
            dec.add([&](const auto) {
                // do nothing as the field has been already decoded above
            });
            _transition_era(0, _eras.size());
            _state->from_zpp(dec);
            _vrf_state->from_zpp(dec);
            dec.run(_sched, "parallel_decoder::run", 1000);
            if (!_subchains.empty()) {
                // Reserve snapshots can be saved to disk before the validation is fully finished.
                // However, they will be renamed into their proper names only when they become valid.
                // Thus, if we load a snapshot we need to merge the subchains.
                for (auto &[offset, sc]: _subchains) {
                    if (!sc)
                        sc.valid_blocks = sc.num_blocks;
                }
                _subchains.merge_valid();
                if (_subchains.size() > 1) [[unlikely]]
                    throw error{"inconsistent subschain list: {}", _subchains};
                const auto &sc = _subchains.rbegin()->second;
                if (sc.offset != 0 || sc.end_offset() != end_offset()) [[unlikely]]
                    throw error{"the local subchain range: [{}:{}] does not match the chain: [0:{}]",
                        sc.offset, sc.end_offset(), end_offset()};
            }
            if (end_offset() != valid_end_offset()) [[unlikely]]
                throw error{"validator state from {} is in inconsistent state valid_end_offset: {} vs end_offset: {}",
                    path, valid_end_offset(), end_offset()};
        } catch (const std::exception &ex) {
            const auto err_path = path + ".err";
            std::filesystem::rename(path, err_path);
            throw error{"loading state failed: {} moved the invalid state file to {}", ex.what(), err_path};
        }
    }

    void state::save_zpp(const std::string &path, const std::unique_ptr<subchain_list> tmp_sc)
    {
        _state->complete_pulsers();
        zpp_encoder ser {};
        ser.add([&](auto) {
            mutex::scoped_lock lk { _subchains_mutex };
            std::unique_ptr<subchain_list> orig_sc {};
            if (tmp_sc) {
                orig_sc = std::make_unique<subchain_list>(_subchains);
                _subchains = std::move(*tmp_sc);
            }
            auto res = zpp::serialize(_subchains);
            if (orig_sc)
                _subchains = std::move(*orig_sc);
            return res;
        });
        ser.add([&](auto) {
            return zpp::serialize(_eras);
        });
        _state->to_zpp(ser);
        _vrf_state->to_zpp(ser);
        ser.run(_sched, "ledger-state:save-state-snapshot");
        ser.save(path, true);
    }

    void state::clear(const init_mode mode)
    {
        _subchains.clear();
        _eras.clear();
        _state = std::make_unique<shelley::state>(_cfg, _sched, mode);
        _vrf_state = std::make_unique<shelley::vrf_state>(_cfg);
        if (mode == init_mode::genesis && _cfg.initial_protocol_version.major >= 2) {
            _state->_apply_param_update({.protocol_ver=_cfg.initial_protocol_version});
            _transition_era(0, _cfg.initial_protocol_version.era());
            track_era(_cfg.initial_protocol_version.era(), 0);
            _state->_initialize_genesis();
        }
    }

    bool state::operator==(const state &o) const
    {
        return _subchains == o._subchains
            && _eras == o._eras
            && *_state == *o._state
            && *_vrf_state == *o._vrf_state;
    }

    void state::track_era(const uint64_t era, const uint64_t slot)
    {
        if (era > 0) [[likely]] {
            if (!_eras.empty() && slot < _eras.back()) [[unlikely]]
                throw error{"era blocks have reported out of order slot {} came after {}", slot, _eras.back()};
            if (era > _eras.size()) [[unlikely]] {
                const auto era_start_slot = !_eras.empty() && era > 2 ? slot - (slot - _eras.back()) % _cfg.shelley_epoch_length : slot;
                while (era > _eras.size()) {
                    _eras.emplace_back(era_start_slot);
                }
            } else if (era < _eras.size()) [[unlikely]] {
                throw error{"a block of era {} came in era {}", era, _eras.size()};
            }
        }
    }

    void state::_transition_ledger_era(const uint64_t from_era, const uint64_t to_era)
    {
        logger::debug("transition_ledger_era from: {} to: {}", from_era, to_era);
        // Protocol versions may be upgraded in large increments.
        // The loop insures that all the necessary internal transitions still happen
        for (size_t new_era = from_era + 1; new_era <= to_era; ++new_era) {
            switch (new_era) {
                case 1:
                case 2:
                case 3:
                case 4:
                    break;
                case 5:
                    _state = std::make_unique<alonzo::state>(std::move(*_state));
                    break;
                case 6:
                    _state = std::make_unique<babbage::state>(std::move(dynamic_cast<alonzo::state &>(*_state)));
                    break;
                case 7:
                    _state = std::make_unique<conway::state>(std::move(dynamic_cast<babbage::state &>(*_state)));
                    break;
                case 8:
                    _state = std::make_unique<dijkstra::state>(std::move(dynamic_cast<conway::state &>(*_state)));
                    break;
                [[unlikely]] default: throw error{"unsupported era: {}", new_era};
            }
        }
    }

    void state::_transition_vrf_era(const uint64_t from_era, const uint64_t to_era)
    {
        logger::debug("transition_vrf_era from: {} to: {}", from_era, to_era);
        for (size_t new_era = from_era + 1; new_era <= to_era; ++new_era) {
            switch (new_era) {
                case 1:
                case 2:
                case 3:
                case 4:
                    break;
                case 5:
                    _vrf_state = std::make_unique<alonzo::vrf_state>(std::move(*_vrf_state));
                    break;
                case 6:
                    _vrf_state = std::make_unique<babbage::vrf_state>(std::move(dynamic_cast<alonzo::vrf_state &>(*_vrf_state)));
                    break;
                case 7:
                    _vrf_state = std::make_unique<conway::vrf_state>(std::move(dynamic_cast<babbage::vrf_state &>(*_vrf_state)));
                    break;
                case 8:
                    // DijkstraNet retains Praos nonce evolution across the era boundary.
                    break;
                [[unlikely]] default: throw error{"unsupported era: {}", new_era};
            }
        }
    }

    void state::_transition_era(const uint64_t from_era, const uint64_t to_era)
    {
        if (from_era < 8 && to_era >= 8 && !_cfg.dijkstra_genesis) [[unlikely]]
            throw error{"Dijkstra transition requires a verified Dijkstra genesis"};
        _transition_vrf_era(from_era, to_era);
        _transition_ledger_era(from_era, to_era);
    }

#include <turbo/cardano/ledger/rules/new-epoch/dispatch.ipp>

    void state::process_cert(const cert_t &cert, const cert_loc_t &loc)
    {
        _state->process_cert(cert, loc);
    }

    void state::process_block_updates(block_update_list &&updates, const bool track_blocks)
    {
        if (track_blocks)
            for (const auto &u: updates)
                track_era(u.era, u.slot);
        _state->_process_block_updates(std::move(updates), track_blocks);
    }

    void state::process_timed_update(update_effects_t &effects, index::timed_update::item &&upd)
    {
        timed_update_t ledger_update {};
        ledger_update.loc = upd.loc;
        ledger_update.update = std::move(upd.update);
        _state->_process_timed_update(effects.collected_collateral, effects.collateral_refund, std::move(ledger_update));
    }

    update_effects_t state::process_timed_updates(timed_update_list &&updates)
    {
        update_effects_t effects {};
        auto [collateral, refund] = _state->_process_timed_updates(std::move(updates));
        effects.collected_collateral = std::move(collateral);
        effects.collateral_refund = refund;
        return effects;
    }

    void state::process_utxo_updates(utxo_update_list &&updates)
    {
        _state->_process_utxo_updates(std::move(updates));
    }

#include <turbo/cardano/ledger/rules/ledger/dispatch.ipp>

    void state::process_updates(updates_t &&updates)
    {
        const auto last_slot = updates.blocks.empty()
            ? optional_slot {} : optional_slot { updates.blocks.back().slot };
        process_block_updates(std::move(updates.blocks));
        auto effects = process_timed_updates(std::move(updates.timed));
        if (last_slot)
            tick(*last_slot);
        process_utxo_updates(std::move(updates.utxos));
        finish_update_processing(std::move(effects));
    }
}
