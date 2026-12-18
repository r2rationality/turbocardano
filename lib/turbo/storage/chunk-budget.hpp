#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <condition_variable>
#include <memory>
#include <mutex>
#include <stop_token>
#include <turbo/storage/chunk-info.hpp>

namespace turbo::storage {
    struct chunk_budget: std::enable_shared_from_this<chunk_budget> {
        struct lease {
            lease(std::shared_ptr<chunk_budget> budget, const uint64_t amount)
                : _budget { std::move(budget) }, _amount { amount }
            {
            }

            ~lease()
            {
                _budget->_release(_amount);
            }

            lease(const lease &) =delete;
            lease &operator=(const lease &) =delete;
        private:
            std::shared_ptr<chunk_budget> _budget;
            uint64_t _amount;
        };

        explicit chunk_budget(const uint64_t limit): _limit { limit }
        {
            if (!_limit) [[unlikely]]
                throw error{ "the chunk memory budget must be greater than zero" };
        }

        std::shared_ptr<lease> acquire(const uint64_t amount, const std::stop_token stop={})
        {
            std::unique_lock lk { _mutex };
            _cv.wait(lk, stop, [&] {
                // Always admit one oversized item when the budget is otherwise empty.
                return chunk_work_policy_t::can_admit(_used, amount, _limit);
            });
            if (stop.stop_requested())
                return {};
            auto reservation = std::make_shared<lease>(shared_from_this(), amount);
            _used += amount;
            return reservation;
        }
    private:
        std::mutex _mutex {};
        std::condition_variable_any _cv {};
        const uint64_t _limit;
        uint64_t _used = 0;

        void _release(const uint64_t amount)
        {
            {
                std::scoped_lock lk { _mutex };
                _used -= amount;
            }
            _cv.notify_all();
        }
    };
}
