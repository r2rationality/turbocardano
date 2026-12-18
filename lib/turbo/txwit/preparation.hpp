#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <algorithm>
#include <span>
#include <vector>
#include <turbo/storage/chunk-info.hpp>

namespace turbo::txwit {
    inline constexpr size_t preparation_partitions = 256;

    // Keep chunk boundaries so each frame is decompressed once and ledger batches stay intact.
    inline void plan_preparation(std::span<const storage::chunk_info *const> chunks, std::span<size_t> counts)
    {
        if (chunks.empty() || chunks.size() != counts.size()) [[unlikely]]
            throw error{"invalid preparation window"};
        std::ranges::fill(counts, 1);
        for (size_t n = chunks.size(); n < preparation_partitions; ++n) {
            size_t selected = 0;
            double largest = 0;
            for (size_t i = 0; i < chunks.size(); ++i) {
                if (counts[i] >= chunks[i]->blocks.size())
                    continue;
                const auto bytes = static_cast<double>(chunks[i]->data_size) / static_cast<double>(counts[i]);
                if (bytes > largest) {
                    largest = bytes;
                    selected = i;
                }
            }
            if (largest == 0)
                break;
            ++counts[selected];
        }
    }

    inline std::vector<size_t> preparation_offsets(const storage::chunk_info &chunk, size_t count)
    {
        const auto &blocks = chunk.blocks;
        if (!count || count > preparation_partitions || count > blocks.size()
                || blocks.front().offset != chunk.offset || blocks.back().end_offset() != chunk.end_offset()) [[unlikely]]
            throw error{"invalid block index for chunk at {}", chunk.offset};
        std::vector<size_t> offsets(count + 1);
        auto first = blocks.begin();
        for (size_t i = 1; i < count; ++i) {
            const auto target = first->offset + (chunk.end_offset() - first->offset) / (count - i + 1);
            const auto last = blocks.end() - static_cast<std::ptrdiff_t>(count - i);
            auto cut = std::ranges::lower_bound(first + 1, last, target, {}, &storage::block_info::offset);
            if (cut > first + 1 && cut->offset > target && cut->offset - target > target - (cut - 1)->offset)
                --cut;
            if (cut->offset <= first->offset || cut->offset >= chunk.end_offset() || (cut - 1)->end_offset() != cut->offset) [[unlikely]]
                throw error{"invalid block boundary in chunk at {}", chunk.offset};
            offsets[i] = cut->offset - chunk.offset;
            first = cut;
        }
        offsets.back() = chunk.data_size;
        return offsets;
    }
}
