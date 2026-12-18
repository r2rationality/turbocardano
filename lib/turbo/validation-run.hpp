#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/scheduler.hpp>
#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>

namespace turbo::validator {
    // Higher priorities run first. Earlier byte offsets also order batches within an epoch.
    constexpr uint64_t priority_span = uint64_t{ 1 } << 62;

    constexpr int64_t witness_priority(uint64_t begin)
    {
        return -static_cast<int64_t>(std::min(begin, priority_span - 1));
    }

    constexpr int64_t vrf_priority(uint64_t epoch)
    {
        return -static_cast<int64_t>(priority_span + std::min(epoch, priority_span - 1));
    }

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

    struct validation_group {
        explicit validation_group(validation_run &run): _run{ run } {}

        [[nodiscard]] auto add_check() const
        {
            _state->pending.fetch_add(1, std::memory_order_relaxed);
            return [group=*this] { group._complete(); };
        }

        void submit(uint64_t begin, std::string name, int64_t priority, auto action) const
        {
            _run.submit(begin, std::move(name), priority, [&run=_run, done=add_check(), begin, action=std::move(action)]() mutable {
                try {
                    action();
                    if (!run.cancelled(begin))
                        done();
                } catch (...) {
                    run.fail(begin);
                    throw;
                }
            });
        }

        void seal(std::function<void()> publish) const
        {
            _state->publish = std::move(publish);
            _complete();
        }
    private:
        struct state {
            // The producer holds one count until seal. Failed or cancelled checks never publish.
            std::atomic_size_t pending{ 1 };
            std::function<void()> publish;
        };
        validation_run &_run;
        std::shared_ptr<state> _state = std::make_shared<state>();

        void _complete() const
        {
            if (_state->pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
                _state->publish();
        }
    };
}
