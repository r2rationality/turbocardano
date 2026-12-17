/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/ledger/state.hpp>
#include <turbo/common/test.hpp>
#include <chrono>
#include <iostream>

namespace {
    using namespace turbo;
    using namespace cardano::ledger;

    void measure_undo(const char *name, update_scope_t scope, size_t batches, size_t width)
    {
        cardano::config cfg{ cardano::config::get() };
        cfg.set_shelley_start_epoch(0);
        state st{ cfg, scheduler::get(), state::init_mode::empty };
        const auto shared = width / 4;
        const auto live = shared + (width - shared) * batches;
        const size_t blocks_per_batch = scope == update_scope_t::block ? 1 : 1000;
        const auto key = [](size_t id, size_t generation) {
            cardano::tx_out_ref ref{ {}, generation };
            ref.hash[0] = static_cast<uint8_t>(id);
            ref.hash[1] = static_cast<uint8_t>(id >> 8);
            return ref;
        };
        const auto output = [&](size_t id, size_t generation) {
            uint8_vector addr(57, 0);
            addr[0] = cfg.shelley_network_id;
            addr[29] = static_cast<uint8_t>(id);
            addr[30] = static_cast<uint8_t>(id >> 8);
            return cardano::tx_out_data{ .address_raw=std::move(addr), .coin=100 + generation };
        };
        utxo_update_list initial(1);
        for (size_t id = 0; id < live; ++id)
            initial.front().try_emplace(key(id, 0), output(id, 0));
        (void)st.process_updates(update_scope_t::epoch, { .utxos=std::move(initial) });

        std::array<double, 5> times{};
        size_t bytes = 0;
        for (size_t round = 0; round <= times.size(); ++round) {
            updates_t changes{};
            changes.utxos.resize(batches);
            for (size_t batch = 0; batch < batches; ++batch) {
                for (size_t block = 0; block < blocks_per_batch; ++block) {
                    auto &entry = changes.blocks.emplace_back();
                    entry.slot = batch * cfg.byron_epoch_length + block;
                    entry.end_offset = (round * batches + batch) * blocks_per_batch + block + 1;
                    entry.era = 1;
                }
                for (size_t i = 0; i < width; ++i) {
                    const auto id = i < shared ? i : i + batch * (width - shared);
                    const auto generation = i < shared ? round * batches + batch : round;
                    auto &part = changes.utxos[batch];
                    part.try_emplace(key(id, generation));
                    part.try_emplace(key(id, generation + 1), output(id, generation + 1));
                }
            }
            const auto start = std::chrono::steady_clock::now();
            const auto undo = st.process_updates(scope, std::move(changes));
            const auto elapsed = std::chrono::steady_clock::now() - start;
            if (round)
                times[round - 1] = std::chrono::duration<double, std::nano>(elapsed).count();
            if (!round) {
                size_t adds = 0, dels = 0;
                for (const auto &part: undo.utxos()) {
                    adds += part.add.size();
                    dels += part.del.size();
                    bytes += part.add.capacity() * sizeof(part.add.front()) + part.del.capacity() * sizeof(cardano::tx_out_ref);
                    for (const auto &[id, data]: part.add)
                        bytes += data.address_raw.capacity();
                }
                expect_equal(adds, live);
                expect_equal(dels, live);
            }
        }
        std::ranges::sort(times);
        std::cerr << fmt::format("{}  {:.1f} ns/UTXO change  {} bytes in undo key, output and address buffers\n",
            name, times[times.size() / 2] / (2 * width * batches), bytes);
    }
}

suite ledger_undo_bench_suite = [] {
    "cardano::ledger::undo"_test = [] {
        measure_undo("block", update_scope_t::block, 1, 128);
        measure_undo("chunk", update_scope_t::chunk, 1, 4096);
        measure_undo("epoch", update_scope_t::epoch, 20, 4096);
    };
};
