#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <array>
#include <mutex>
#include <turbo/container/flat_map.hpp>
#include <turbo/plutus/context.hpp>

namespace turbo::txwit {
    // One ledger view per batch. Only external reference inputs can share this snapshot.
    struct reference_inputs {
        using snapshot = std::shared_ptr<const plutus::stored_txo>;

        snapshot get(const cardano::tx_out_ref &id, const auto &resolve)
        {
            const auto idx = std::hash<cardano::tx_out_ref>{}(id) + static_cast<size_t>(id.idx);
            auto &shard = _shards[idx % _shards.size()];
            std::lock_guard lock{ shard.mutex };
            auto &entry = shard.entries[id];
            if (entry)
                return entry;
            auto output = std::make_shared<plutus::stored_txo>(id, resolve());
            // Populate the lazy hash on our own copy before publishing it to workers.
            if (output->data.script_ref)
                static_cast<void>(output->data.script_ref->hash());
            entry = std::move(output);
            return entry;
        }
    private:
        struct shard_t {
            std::mutex mutex;
            flat_map<cardano::tx_out_ref, snapshot> entries;
        };
        std::array<shard_t, 64> _shards;
    };
}
