#pragma once
/* This file is part of TurboCardano project: https://github.com/r2rationality/turbocardano
 * Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com)
 * License: https://github.com/r2rationality/turbocardano/blob/main/LICENSE */

#include <turbo/plutus/builtins.hpp>

namespace turbo::plutus {
    template<term_mode Mode>
    struct term_builder {
        allocator &alloc;

        term application(term fun, const size_t forces, auto has_arg, auto read_arg) const
        {
            for (size_t i = 0; i < forces; ++i)
                fun = term { alloc, force { fun } };
            while (has_arg())
                fun = term { alloc, apply { fun, read_arg() } };
            return fun;
        }

        term application(const t_builtin builtin, const size_t forces, auto has_arg, auto read_arg) const
        {
            if constexpr (Mode == term_mode::optimized) {
                const auto &desc = builtins::descriptor(builtin.tag);
                if (forces == desc.polymorphic_args && desc.num_args > 0
                        && desc.num_args <= builtin_args::max_size) [[likely]] {
                    boost::container::static_vector<term, builtin_args::max_size> args {};
                    while (args.size() < desc.num_args && has_arg())
                        args.emplace_back(read_arg());
                    const auto fun = term::builtin_spine(alloc, builtin.tag, desc.polymorphic_args,
                        { args.data(), args.size() });
                    return application(fun, 0, has_arg, read_arg);
                }
            }
            return application(term { alloc, builtin }, forces, has_arg, read_arg);
        }
    };
}
