#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/scheduler.hpp>
#include <atomic>
#include <exception>
#include <limits>
#include <mutex>

namespace turbo::validator {
    struct validation_run {
        explicit validation_run(scheduler &sched): _sched{ sched } {}

        uint64_t limit() const { return _limit.load(std::memory_order_acquire); }
        bool failed() const { return limit() != no_failure; }
        bool cancelled(uint64_t begin) const { return begin >= limit(); }

        std::exception_ptr failure() const
        {
            if (!failed())
                return {};
            std::lock_guard lock{ _mutex };
            return _failure;
        }

        void check(uint64_t begin) const
        {
            if (cancelled(begin)) [[unlikely]]
                std::rethrow_exception(failure());
        }

        void submit(uint64_t begin, std::string name, int64_t priority, auto action)
        {
            if (cancelled(begin)) [[unlikely]]
                return;
            _sched.submit(std::move(name), priority, [this, begin, action=std::move(action)]() mutable {
                if (!cancelled(begin))
                    action();
            }, task_range{ this, begin });
        }

        void submit_part(const scheduler::submit_func_t &submit, uint64_t begin, const std::string &group,
            int64_t priority, auto action)
        {
            if (cancelled(begin)) [[unlikely]]
                return;
            submit({ priority, group, [this, begin, action=std::move(action)] {
                if (cancelled(begin)) [[unlikely]]
                    return;
                try {
                    action();
                } catch (...) {
                    fail(begin);
                    throw;
                }
            }, task_range{ this, begin } });
        }

        void fail(uint64_t begin, std::exception_ptr cause = std::current_exception())
        {
            {
                std::lock_guard lock{ _mutex };
                if (cancelled(begin))
                    return;
                _failure = std::move(cause);
                _limit.store(begin, std::memory_order_release);
            }
            _sched.cancel([&](const auto &, const auto &param) {
                const auto *range = param ? std::any_cast<task_range>(&*param) : nullptr;
                return range && range->run == this && range->begin >= begin;
            });
        }

        // Called only after draining all workers for the preceding attempt.
        void reset()
        {
            std::lock_guard lock{ _mutex };
            _failure = {};
            _limit.store(no_failure, std::memory_order_release);
        }
    private:
        struct task_range {
            const validation_run *run;
            uint64_t begin;
        };
        static constexpr auto no_failure = std::numeric_limits<uint64_t>::max();
        scheduler &_sched;
        std::atomic_uint64_t _limit{ no_failure };
        mutable std::mutex _mutex;
        std::exception_ptr _failure;
    };
}
