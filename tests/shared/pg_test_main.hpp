/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file pg_test_main.hpp
 * @brief What a test binary of the module that has its own main() returns: what its cases decided, or qb's no-case-ran
 *        code when every case it was asked to run skipped itself (Huly QB-1283).
 *
 * A binary with its own main() keeps it: qb's main(), which returns the no-case-ran code, is an archive member that
 * main() hides. So each main() of the module returns run_all_tests(): a binary of which no case ran exits with qb's
 * no-case-ran code, the entry's SKIP_RETURN_CODE, and CTest reads it Skipped by its exit code -- never by a phrase it
 * printed. The module and qb are one train: qb's header is required, with no fallback. A qb without it stops the
 * compile here (the header is not found); a target that lacks QB_TEST_NO_CASE_RAN_EXIT_CODE stops it in the header (its
 * #error) -- never a binary that returns RUN_ALL_TESTS() bare and reads Passed with every case skipped.
 */

#ifndef QBM_PGSQL_TESTS_SHARED_PG_TEST_MAIN_HPP
#define QBM_PGSQL_TESTS_SHARED_PG_TEST_MAIN_HPP

#include <gtest/gtest.h>

#include "qb_test_no_case_ran.h" // qb's tests/shared/, on every test target's include path through qb-test-main

namespace qb::pg::test {

/// RUN_ALL_TESTS(), its result -- or qb's no-case-ran code when every case the binary was asked to run skipped itself.
[[nodiscard]] inline int
run_all_tests() {
    return ::qb::test::no_case_ran_or(RUN_ALL_TESTS());
}

} // namespace qb::pg::test

#endif // QBM_PGSQL_TESTS_SHARED_PG_TEST_MAIN_HPP
