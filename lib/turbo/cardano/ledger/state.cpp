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
    std::vector<update_undo_t> state::advance_slot(const uint64_t target)
    {
        if (_state->_params.protocol_ver.major < 2 || target < last_slot())
            throw error { "cannot advance ledger slot from {} to {}", last_slot(), target };
        std::vector<update_undo_t> undo;
        const auto tick_at = [&](const uint64_t epoch_slot) {
            _state->_epoch_slot = epoch_slot;
            _state->_tick(slot::from_epoch(_state->_epoch, epoch_slot, _cfg));
            _state->run_pulser_if_ready();
        };
        try {
            for (;;) {
                const uint64_t start = slot::from_epoch(_state->_epoch, _cfg);
                const auto end = std::min(target - start, _cfg.shelley_epoch_length - 1);
                undo.emplace_back(_apply(update_scope_t::epoch, {}, [&] {
                    for (const auto checkpoint: { _cfg.shelley_randomness_stabilization_window + 1, _cfg.shelley_rewards_ready_slot })
                        if (_state->_epoch_slot < checkpoint && checkpoint < end)
                            tick_at(checkpoint);
                    tick_at(end);
                }, { .tick=end }));
                if (target - start < _cfg.shelley_epoch_length)
                    break;
                undo.emplace_back(start_epoch(_state->_epoch + 1));
            }
        } catch (...) {
            while (!undo.empty()) {
                rollback(std::move(undo.back()));
                undo.pop_back();
            }
            throw;
        }
        return undo;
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

    void state::load_zpp(const std::string &path, const std::function<void(buffer)> &read_undo)
    {
        clear(init_mode::empty);
        try {
            parallel_decoder dec { path };
            dec.add([&](buffer bytes) {
                auto header = std::tie(_subchains, _undo_tip);
                if (zpp::deserialize(header, bytes) != bytes.size()) [[unlikely]]
                    throw error("invalid ledger checkpoint header");
            });
            const auto eras = dec.at(1);
            const auto extra = eras.subbuf(zpp::deserialize(_eras, eras));
            uint64_t active_era = _eras.size();
            if (!extra.empty() && zpp::deserialize(active_era, extra) != extra.size()) [[unlikely]]
                throw error("invalid ledger era override");
            dec.add([](buffer) {});
            dec.add([&](buffer bytes) {
                if (read_undo)
                    read_undo(bytes);
            });
            _transition_era(0, active_era);
            _state->from_zpp(dec);
            _vrf_state->from_zpp(dec);
            dec.run(_sched, "parallel_decoder::run", 1000);
            if (!_subchains.empty()) {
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

    void state::save_zpp(const std::string &path, const std::function<uint8_vector()> &write_undo) const
    {
        zpp_encoder ser{};
        ser.add([&](auto) {
            mutex::scoped_lock lk{ _subchains_mutex };
            return zpp::serialize(std::tie(_subchains, _undo_tip));
        });
        ser.add([&](auto) {
            auto eras = zpp::serialize(_eras);
            // Block history and protocol activation can advance independently.
            const auto active_era = params().protocol_ver.era();
            if (active_era != _eras.size()) [[unlikely]]
                eras << zpp::serialize(active_era);
            return eras;
        });
        ser.add([&](auto) { return write_undo ? write_undo() : uint8_vector{}; });
        _state->to_zpp(ser);
        _vrf_state->to_zpp(ser);
        ser.run(_sched, "ledger-state:save-state-snapshot");
        ser.save(path, true);
    }

    void state::clear(const init_mode mode)
    {
        _undo_tip = 0;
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

#include <turbo/cardano/ledger/rules/ledger/dispatch.ipp>
}
