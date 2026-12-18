#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ. License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/common/scheduler.hpp>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stop_token>
#include <vector>

namespace turbo::validator {
    // Both kinds of deferred checks follow chain order, including within the same epoch.
    constexpr int64_t validation_priority(uint64_t begin)
    {
        return -1 - static_cast<int64_t>(std::min<uint64_t>(begin, std::numeric_limits<int64_t>::max()));
    }

    struct validation_run {
        static constexpr size_t parse_window(size_t workers)
        {
            return std::max<size_t>(50, workers + workers / 2);
        }

        explicit validation_run(scheduler &sched):
            _sched{ sched }, _parse_ends(parse_window(sched.num_workers())) {}

        uint64_t limit() const { return _limit.load(std::memory_order_acquire); }
        bool failed() const { return limit() != no_failure; }
        bool cancelled(uint64_t begin) const { return begin >= limit(); }

        size_t max_parse_chunks() const { return _parse_ends.size(); }

        // The ledger owns a chunk as soon as it takes the work, including any pending checks.
        [[nodiscard]] bool admit_parse(uint64_t end, std::stop_token stop = {})
        {
            if (_sched.num_workers() == 1) [[unlikely]]
                _sched.process(true);
            std::unique_lock lock{ _mutex };
            _progress.wait(lock, stop, [&] { return _taken >= _parse_ends[_next_parse] || _parse_done || failed(); });
            if (stop.stop_requested() || _parse_done || failed())
                return false;
            _parse_ends[_next_parse] = end;
            if (++_next_parse == max_parse_chunks())
                _next_parse = 0;
            return true;
        }

        void continue_open_epoch(uint64_t begin, uint64_t end)
        {
            {
                std::lock_guard lock{ _mutex };
                const auto last = (_next_parse ? _next_parse : max_parse_chunks()) - 1;
                auto &oldest = _parse_ends[_next_parse];
                if (oldest <= begin || _parse_ends[last] != end)
                    return;
                // One fragmented epoch fills the entire window. Read one more chunk to find its end.
                oldest = 0;
            }
            _progress.notify_one();
        }

        void finish_parsing()
        {
            {
                std::lock_guard lock{ _mutex };
                _parse_done = true;
            }
            _progress.notify_one();
        }

        void taken_through(uint64_t end)
        {
            {
                std::lock_guard lock{ _mutex };
                _taken = end;
            }
            _progress.notify_one();
        }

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
            _progress.notify_one();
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
            _taken = 0;
            std::ranges::fill(_parse_ends, 0);
            _next_parse = 0;
            _parse_done = false;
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
        std::condition_variable_any _progress;
        uint64_t _taken = 0;
        std::vector<uint64_t> _parse_ends;
        size_t _next_parse = 0;
        bool _parse_done = false;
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
