#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/cardano/ledger/state.hpp>
#include <turbo/common/numeric-cast.hpp>
#include <turbo/crypto/blake2b.hpp>
#include <turbo/validation-run.hpp>
#include <turbo/zpp.hpp>
#include <algorithm>
#include <deque>
#include <limits>
#include <ranges>

namespace turbo::validator {
    struct undo_segment_t {
        uint64_t begin, end;
        size_t num_blocks;
        uint64_t epoch = 0;
        std::vector<cardano::ledger::update_undo_t> records{};

        void revert(cardano::ledger::state &ledger)
        {
            for (auto &record: std::views::reverse(records))
                ledger.rollback(std::move(record));
            if (ledger.end_offset() != begin) [[unlikely]]
                throw error("undo did not reach the segment boundary");
        }

        static constexpr size_t frame_size = 4U << 20;

        static uint8_vector uncompressed_frame(buffer input)
        {
            if (input.size() > frame_size) [[unlikely]]
                throw error("uncompressed Zstd frame too large");
            // RFC 8878 single-segment frame, four-byte content size, raw blocks.
            constexpr size_t block_size = 128U << 10;
            uint8_vector frame{ 0x28, 0xb5, 0x2f, 0xfd, 0xa0 };
            frame.reserve(9 + input.size() + 3 * std::max<size_t>(1, (input.size() + block_size - 1) / block_size));
            const auto append_le = [&](size_t value, size_t bytes) {
                for (size_t i = 0; i < bytes; ++i, value >>= 8)
                    frame.push_back(static_cast<uint8_t>(value));
            };
            append_le(input.size(), 4);
            do {
                const auto size = std::min(input.size(), block_size);
                append_le((size << 3) | (size == input.size()), 3);
                frame.insert(frame.end(), input.begin(), input.begin() + size);
                input = input.subspan(size);
            } while (!input.empty());
            return frame;
        }

        template<typename Archive>
        static ::zpp::bits::errc serialize(Archive &archive, auto &v)
        {
            auto count = numeric_cast<uint32_t>(v.records.size());
            archive(v.begin, v.end, v.num_blocks, count).or_throw();
            if constexpr (Archive::kind() == ::zpp::bits::kind::out) {
                uint8_vector frame;
                for (const auto &record: v.records) {
                    const auto raw = record.encode();
                    buffer remaining{ raw };
                    archive(numeric_cast<uint32_t>((raw.size() + frame_size - 1) / frame_size)).or_throw();
                    while (!remaining.empty()) {
                        const auto part = remaining.first(std::min(remaining.size(), frame_size));
                        try {
                            zstd::compress(frame, part, 1, frame_size);
                        } catch (...) {
                            frame = uncompressed_frame(part);
                        }
                        archive(frame).or_throw();
                        remaining = remaining.subspan(part.size());
                    }
                }
            } else {
                for (uint32_t i = 0; i < count; ++i) {
                    std::vector<buffer> frames;
                    archive(frames).or_throw();
                    v.records.emplace_back(decode(frames));
                }
            }
            return {};
        }

        static cardano::ledger::update_undo_t decode(const std::vector<buffer> &frames)
        {
            size_t size = 0;
            for (const auto &frame: frames) {
                const auto len = zstd::decompressed_size(frame);
                if (len > frame_size || len > std::numeric_limits<size_t>::max() - size) [[unlikely]]
                    throw error("invalid undo frame size");
                size += len;
            }
            uninitialized_bytes_t raw{ size };
            auto remaining = raw.bytes();
            for (const auto &frame: frames) {
                auto dest = remaining.first(zstd::decompressed_size(frame));
                zstd::decompress(dest, frame);
                remaining = remaining.subspan(dest.size());
            }
            return cardano::ledger::update_undo_t::decode(raw);
        }
    };

    struct undo_history_t {
        // Admission precedes both witness submission and the first undo record for an epoch.
        static constexpr size_t max_inflight_epochs = 5;
        std::deque<undo_segment_t> segments{};
        size_t num_blocks = 0;
        uint64_t pruned_through = 0;

        void clear()
        {
            segments.clear();
            num_blocks = pruned_through = 0;
        }

        uint64_t begin_offset(uint64_t end) const
        {
            return segments.empty() ? end : segments.front().begin;
        }

        uint64_t boundary_at_or_before(uint64_t end, uint64_t limit) const
        {
            for (const auto &segment: std::views::reverse(segments)) {
                if (end <= limit)
                    break;
                if (segment.end == end)
                    end = segment.begin;
            }
            return end <= limit ? end : 0;
        }

        bool full(uint64_t valid, uint64_t next_epoch) const
        {
            if (segments.size() < max_inflight_epochs || segments.back().epoch == next_epoch)
                return false;
            size_t epochs = 1;
            for (const auto &segment: std::views::reverse(segments)) {
                if (segment.end <= valid)
                    break;
                if (segment.epoch != next_epoch) {
                    if (++epochs > max_inflight_epochs)
                        return true;
                    next_epoch = segment.epoch;
                }
            }
            return false;
        }

        void prune(uint64_t valid, uint64_t k)
        {
            if (valid > pruned_through && num_blocks > k) {
                pruned_through = valid;
                auto available = num_blocks;
                for (const auto &segment: std::views::reverse(segments)) {
                    if (segment.end <= valid)
                        break;
                    available -= segment.num_blocks;
                }
                while (!segments.empty() && available >= k && available - k >= segments.front().num_blocks) {
                    available -= segments.front().num_blocks;
                    num_blocks -= segments.front().num_blocks;
                    segments.pop_front();
                }
            }
        }

        void write(auto &out, validation_run *run) const
        {
            out(numeric_cast<uint32_t>(segments.size())).or_throw();
            for (const auto &segment: segments) {
                try {
                    out(segment).or_throw();
                } catch (...) {
                    if (run)
                        run->fail(segment.begin);
                    throw;
                }
            }
        }

        uint8_vector encode(validation_run *run = nullptr) const
        {
            uint8_vector data;
            ::zpp::bits::out out{ data };
            write(out, run);
            data << crypto::blake2b::digest<cardano::block_hash>(data);
            return data;
        }

        void load(const buffer data, uint64_t end)
        {
            constexpr auto hash_size = sizeof(cardano::block_hash);
            if (data.size() < hash_size) [[unlikely]]
                throw error("missing undo checksum");
            const auto payload = data.subbuf(0, data.size() - hash_size);
            if (data.subbuf(payload.size()) != static_cast<buffer>(crypto::blake2b::digest<cardano::block_hash>(payload))) [[unlikely]]
                throw error("invalid undo checksum");
            clear();
            if (zpp::deserialize(segments, payload) != payload.size()) [[unlikely]]
                throw error("invalid undo history");
            for (const auto &segment: std::views::reverse(segments)) {
                if (segment.end != end || segment.begin >= end || !segment.num_blocks || segment.records.empty()) [[unlikely]]
                    throw error("discontinuous undo history");
                end = segment.begin;
                num_blocks += segment.num_blocks;
            }
        }
    };
}
