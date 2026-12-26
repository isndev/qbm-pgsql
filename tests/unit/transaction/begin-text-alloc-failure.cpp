/**
 * @file unit/transaction/begin-text-alloc-failure.cpp
 * @brief The text of a transaction mode is whole, or its `std::bad_alloc` goes to the caller (Huly QB-1284).
 *
 * It is what follows BEGIN: cut short, the block opens in another mode than the one asked for, and nothing says so. A
 * `std::ostream` keeps a refused allocation to itself and gives the text it had: with MSVC's library, none at all -- a
 * transaction asked SERIALIZABLE and READ ONLY began READ COMMITTED and READ WRITE. Each allocation of the text is
 * refused in turn, and the same for the alias a connection string gives itself.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <cstddef>
#include <gtest/gtest.h>
#include <new>
#include <string>
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

namespace {
thread_local std::size_t refuse_nth = 0; ///< the allocation refused, counted from 1; 0: none
} // namespace

bool
qb::test::global_allocation::admit(std::size_t size) noexcept {
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // What MSVC's debug library makes for itself in the constructors it declares noexcept: refused, the program ends there.
    if (size <= sizeof(std::_Container_proxy))
        return true;
#endif
    static_cast<void>(size);
    return refuse_nth == 0 || --refuse_nth != 0;
}

namespace {

/// Refuses each allocation of @p make in turn: it throws, or gives @p whole. Returns how many were refused.
template <typename Make>
std::size_t
whole_or_refused(Make const &make, std::string const &whole) {
    for (std::size_t nth = 1;; ++nth) {
        std::string made;
        bool        thrown = false;
        refuse_nth         = nth;
        try {
            made = make();
        } catch (std::bad_alloc const &) {
            thrown = true;
        }
        const bool reached = refuse_nth == 0;
        refuse_nth         = 0;
        if (!thrown) {
            EXPECT_EQ(made, whole) << "allocation " << nth << (reached ? " refused" : ", none refused");
        }
        if (!reached)
            return nth - 1;
    }
}

using qb::pg::isolation_level;
using qb::pg::transaction_mode;

TEST(BeginTextAllocFailure, ATransactionModeIsWholeOrRefused) {
    const auto text = [](transaction_mode mode) {
        return [mode] {
            return to_string(mode);
        };
    };
    EXPECT_GE(whole_or_refused(text(transaction_mode{isolation_level::serializable}), " ISOLATION LEVEL serializable"), 1u);
    EXPECT_GE(whole_or_refused(text(transaction_mode{isolation_level::repeatable_read, true, true}),
                               " ISOLATION LEVEL repeatable read, READ ONLY, DEFERRABLE"),
              1u);
    // 22 characters: libc++ keeps them in the string itself
    whole_or_refused(text(transaction_mode{isolation_level::read_committed, true, true}), " READ ONLY, DEFERRABLE");
}

TEST(BeginTextAllocFailure, AnAliasIsWholeOrRefused) {
    qb::pg::connection_options options;
    options.user     = "a-user-of-some-length";
    options.uri      = "a-host-of-some-length:5432";
    options.database = "a-database-of-some-length";
    EXPECT_GE(whole_or_refused(
                  [&options] {
                      auto named = options;
                      named.generate_alias();
                      return std::string(named.alias);
                  },
                  "a-user-of-some-length@a-host-of-some-length:5432[a-database-of-some-length]"),
              1u);
}

} // namespace
