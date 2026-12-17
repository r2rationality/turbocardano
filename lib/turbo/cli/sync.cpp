/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <limits>
#include <turbo/sync/p2p.hpp>
#include "common.hpp"

namespace turbo::cli::sync_p2p {
    using namespace turbo::cardano::network;
    using namespace turbo::cardano;

    struct cmd: command {
        void configure(config &cmd) const override
        {
            cmd.name = "sync";
            cmd.desc = "synchronize the blockchain with a peer on the Cardano Network";
            cmd.args.expect({ "<data-dir>" });
            cmd.opts.emplace("max-epoch", "do not synchronize beyond this epoch");
            cmd.opts.emplace("max-slot", "do not synchronize beyond this slot");
            cmd.opts.emplace("peer-host", "a Cardano Network host to connect to");
            cmd.opts.try_emplace("peer-port", "a TCP port to use for connecting to a Cardano Network peer", "3001");
            cmd.opts.try_emplace("validation", "transaction witness validation (full or none)", "full");
            cmd.opts.emplace("no-vrf-validation", "trust block VRF proofs and leader eligibility without validating them");
            cmd.opts.emplace("max-inflight-mib", fmt::format(
                "maximum estimated memory for queued and active sync chunks; defaults to {} MiB per scheduler worker",
                storage::chunk_work_policy_t::bytes_per_worker >> 20));
            cmd.opts.emplace("max-undo-mib", "memory budget for ledger undo, including the security window, in MiB");
            cmd.opts.emplace("version-min", "a minimum Cardano protocol version to request");
            cmd.opts.emplace("version-max", "a maximum Cardano protocol version to request");
        }

        void run(const arguments &args, const options &opts) const override
        {
            const auto &data_dir = args.at(0);
            std::optional<network::address> addr{};
            optional_slot max_slot{};
            version_config_t versions{};
            if (const auto opt_it = opts.find("max-slot"); opt_it != opts.end() && opt_it->second)
                max_slot = std::stoull(*opt_it->second);
            if (const auto opt_it = opts.find("max-epoch"); opt_it != opts.end() && opt_it->second)
                max_slot = cardano::slot::from_epoch(std::stoull(*opt_it->second),  cardano::config::get().shelley_epoch_length - 1,cardano::config::get());
            if (const auto opt_it = opts.find("version-min"); opt_it != opts.end() && opt_it->second)
                versions.min = std::stoull(*opt_it->second);
            if (const auto opt_it = opts.find("version-max"); opt_it != opts.end() && opt_it->second)
                versions.max = std::stoull(*opt_it->second);
            const auto budget = [&](const std::string &name) {
                size_t bytes = 0;
                if (const auto it = opts.find(name); it != opts.end() && it->second) {
                    const auto mib = std::stoull(*it->second);
                    if (!mib || mib > (std::numeric_limits<size_t>::max() >> 20U)) [[unlikely]]
                        throw error{"invalid {} value: {}", name, mib};
                    bytes = static_cast<size_t>(mib) << 20U;
                }
                return bytes;
            };
            if (const auto opt_it = opts.find("peer-host"); opt_it != opts.end() && opt_it->second)
                addr.emplace(*opt_it->second, *opts.at("peer-port"));
            if (max_slot)
                logger::info("max_slot: {}", slot{*max_slot, cardano::config::get()});
            if (addr)
                logger::info("addr: {}", *addr);
            const auto validation = sync::validation_mode_from_text(opts.at("validation").value());
            chunk_registry cr{ data_dir, chunk_registry_settings_t{
                .validate_vrf=!opts.contains("no-vrf-validation"), .validation=validation, .max_undo_bytes=budget("max-undo-mib")
            }};
            sync::p2p::syncer syncer{cr, budget("max-inflight-mib")};
            const auto peer = syncer.find_peer(addr, versions);
            syncer.sync(peer, max_slot);
        }
    };
    static auto instance = command::reg(std::make_shared<cmd>());
}
