/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file pg_integration_fixture.hpp
 * @brief Shared skip-not-fail base for qbm-pgsql integration (`REQUIRES live`) tests.
 *
 * Integration tests need a live `postgres:5432`. The DSN is already env-overridable via
 * `test_config.hpp` (`QB_PG_DSN`); this header adds the missing half of the conventions
 * contract (dev/tests-audit/_CONVENTIONS.md §4.5): if the daemon is unreachable the test is
 * `GTEST_SKIP`-ped (never `ASSERT_TRUE(false)` / thrown), printing the exact sentinel
 * `QBM_INTEGRATION_SKIP_DAEMON_UNREACHABLE` that the CMake helper wires into CTest's
 * `SKIP_REGULAR_EXPRESSION` (via `REQUIRES live`), so a daemon-down run reports
 * **Skipped, not Failed** and `ctest -LE live` stays green.
 *
 * Replaces the legacy mix (some fixtures `ASSERT_TRUE(connect)` hard-fail, some skip).
 */

#ifndef QBM_PGSQL_TESTS_SHARED_PG_INTEGRATION_FIXTURE_HPP
#define QBM_PGSQL_TESTS_SHARED_PG_INTEGRATION_FIXTURE_HPP

#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <qb/io/async.h>
#include <qb/io/reconnect.h>
#include <qbm/pgsql/pgsql.h>
#include "test_config.hpp"

namespace qb::pg::test {

/// Exact phrase CTest's SKIP_REGULAR_EXPRESSION matches (set by `REQUIRES live`) to mark a
/// daemon-down binary as Skipped. Keep in sync with qb/cmake/qbFunctions.cmake.
inline constexpr const char *kDaemonUnreachableSentinel = "QBM_INTEGRATION_SKIP_DAEMON_UNREACHABLE";

/**
 * @brief Attempt to connect a database to @p dsn (default `QB_PG_DSN`). Returns true on
 * success; never throws — the caller decides what a false return means.
 */
[[nodiscard]] inline bool
pg_try_connect(qb::pg::tcp::database &db, const std::string &dsn = dsn_tcp_string()) {
    qb::io::async::init();
    return static_cast<bool>(qb::io::async::run_sync(db.connect(dsn)));
}

/**
 * @brief Why @p db did not connect, in the client's own words: its `down_reason()` and the error it holds once a
 * `connect()` resolved false -- a connection refused, a time-out, an authentication method this build cannot answer
 * (a build without OpenSSL: neither MD5 nor SCRAM), a wrong password, a missing database each read as themselves in
 * a skip or a failure, never as "not reachable" alone.
 */
template <typename Db>
[[nodiscard]] std::string
pg_connect_error(Db const &db) {
    return std::string{qb::io::down_reason_name(db.down_reason())} + ": " + db.error().what();
}

/// What a fixture whose first connection to @p dsn failed prints after @ref kDaemonUnreachableSentinel: the DSN and
/// the client's own error.
template <typename Db>
[[nodiscard]] std::string
pg_unreachable(Db const &db, std::string const &dsn = dsn_tcp_string()) {
    return " (postgres at " + dsn + ": the client's connect failed -- " + pg_connect_error(db) + ")";
}

/**
 * @brief Base fixture for pgsql integration tests. Derive and use `db_` in the test body.
 *
 * `SetUp()` connects-or-skips against `QB_PG_DSN`, the skip carrying the client's own error. The `GTEST_SKIP` runs in
 * `SetUp`'s scope (required for the skip to take effect); fixtures that need a different DSN call
 * `pg_try_connect(*db_, dsn)` themselves and skip with @ref kDaemonUnreachableSentinel. The sentinel marks the whole
 * BINARY skipped (and hides any failure printed beside it): it is printed only where the binary's daemon is
 * unreachable, never by an assertion and never for a second connection after the first one connected -- that is a
 * failure with its own message.
 */
class PgIntegrationTest : public ::testing::Test {
protected:
    std::unique_ptr<qb::pg::tcp::database> db_;

    void
    SetUp() override {
        db_ = std::make_unique<qb::pg::tcp::database>();
        if (!pg_try_connect(*db_))
            GTEST_SKIP() << kDaemonUnreachableSentinel << pg_unreachable(*db_);
    }
};

} // namespace qb::pg::test

#endif // QBM_PGSQL_TESTS_SHARED_PG_INTEGRATION_FIXTURE_HPP
