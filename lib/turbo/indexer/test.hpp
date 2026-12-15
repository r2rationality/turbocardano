#pragma once

#include <turbo/chunk-registry.hpp>
#include <turbo/common/scope-exit.hpp>
#include <turbo/storage/test.hpp>

namespace turbo::indexer {
    inline chunk_registry create_indexed_fixture(const std::string &directory, scheduler &sched, file_remover &remover)
    {
        const chunk_registry source { storage::sample_registry_path(), chunk_registry_settings_t {
            .mode=chunk_registry::mode::store, .fr=remover, .sched=sched } };
        std::filesystem::copy(source.data_dir() / "compressed", std::filesystem::path { directory } / "compressed",
            std::filesystem::copy_options::recursive);
        const auto indexers = default_list(directory, sched);
        storage::replay_batch_t batch { sched };
        for (const auto &[offset, chunk]: source.chunks()) {
            batch.admit(chunk.data_size, chunk.compressed_size);
            sched.submit("index-fixture-chunk", 100, [&source, &indexers, &chunk] {
                chunk_indexer_list_t writers;
                writers.reserve(indexers.size());
                for (const auto &[name, indexer]: indexers) {
                    writers.emplace_back(indexer->make_chunk_indexer("update", chunk.offset));
                }
                const auto raw = zstd::read(source.full_path(chunk.rel_path()));
                storage::block_reader_t reader { raw, chunk.offset, source.config() };
                while (!reader.done()) {
                    writers.index_block(reader.next());
                }
            });
        }
        batch.drain();
        const merger::slice slice { 0, source.num_bytes(), source.max_slot() };
        std::vector<std::string> temporary;
        scope_exit drain { [&] { logger::run_log_errors([&] { sched.process(true); }); } };
        for (const auto &[name, indexer]: indexers) {
            std::vector<std::string> inputs;
            for (const auto &[offset, chunk]: source.chunks()) {
                inputs.emplace_back(indexer->chunk_path("update", chunk.offset));
            }
            temporary.insert(temporary.end(), inputs.begin(), inputs.end());
            indexer->merge("index-fixture", 100, inputs, indexer->reader_path(slice.slice_id), [] {});
        }
        sched.process(true);
        drain.release();
        for (const auto &path: temporary) {
            std::filesystem::remove(path);
        }
        json::save_pretty(directory + "/index/state.json", json::array { slice.to_json() });
        return chunk_registry { directory, chunk_registry_settings_t {
            .mode=chunk_registry::mode::index, .fr=remover, .sched=sched } };
    }
}
