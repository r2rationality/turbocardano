#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <array>
#include <atomic>
#include <memory_resource>
#include <mutex>
#include <new>
#include <optional>
#include <tuple>
#include <turbo/container/flat_map.hpp>
#include <turbo/plutus/flat.hpp>

namespace turbo::plutus {
    struct program_cache {
        explicit program_cache(size_t arena_limit=64U << 20): _storage{arena_limit} {}

        size_t size() const;
    private:
        friend struct context;
        struct full: std::bad_alloc {};

        struct storage final: std::pmr::memory_resource {
            explicit storage(size_t max_bytes): limit{max_bytes} {}

            const size_t limit;
            std::atomic_size_t bytes = 0;

            void *do_allocate(size_t size, size_t alignment) override
            {
                auto used = bytes.load(std::memory_order_relaxed);
                do {
                    if (size > limit - used)
                        throw full{};
                } while (!bytes.compare_exchange_weak(used, used + size, std::memory_order_relaxed));
                return std::pmr::new_delete_resource()->allocate(size, alignment);
            }

            void do_deallocate(void *ptr, size_t size, size_t alignment) override
            {
                std::pmr::new_delete_resource()->deallocate(ptr, size, alignment);
            }

            bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override
            {
                return this == &other;
            }
        };

        using key = std::tuple<cardano::script_hash, cardano::script_type, uint64_t, uint64_t>;
        struct shard {
            mutable std::mutex mutex;
            std::optional<allocator> arena;
            flat_map<key, flat::script> programs;
            bool saturated = false;
        };

        storage _storage;
        std::array<shard, 32> _shards;

        std::optional<flat::script> get(const cardano::script_info &, const cardano::protocol_version &);
    };
}
