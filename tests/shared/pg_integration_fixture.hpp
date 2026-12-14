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
#include <chrono>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <qb/io/async.h>
#include <qb/io/tcp/socket.h>
#include <qb/io/reconnect.h>
#include <qbm/pgsql/pgsql.h>
#include "test_config.hpp"

namespace qb::pg::test {

/// Exact phrase CTest's SKIP_REGULAR_EXPRESSION matches (set by `REQUIRES live`) to mark a
/// daemon-down binary as Skipped. Keep in sync with qb/cmake/qbFunctions.cmake.
inline constexpr const char *kDaemonUnreachableSentinel = "QBM_INTEGRATION_SKIP_DAEMON_UNREACHABLE";
/// The phrase a binary whose cases need a configuration prints when that configuration is absent -- QB_PG_SSL_DSN not
/// set for the TLS cases --: CTest reports it Skipped too (tests/CMakeLists.txt adds it to that binary's skip regex), and
/// it says no daemon is unreachable (Huly QB-1283).
inline constexpr const char *kNotConfiguredSentinel = "QBM_INTEGRATION_SKIP_NOT_CONFIGURED";

/**
 * @brief The DSNs a connection of this process reached (its `connect()` became ready), process-wide. A fixture that
 * cannot connect to one of them FAILS -- the daemon was there and went away, or it refuses this connection -- and
 * never prints @ref kDaemonUnreachableSentinel, which says "this binary's daemon is unreachable" and would mark the
 * whole binary skipped, every failure in it hidden (QB_PG_DAEMON_UNREACHABLE).
 */
[[nodiscard]] inline std::set<std::string> &
pg_reached_dsns() {
    static std::set<std::string> reached;
    return reached;
}

/// Note that a connection of this process reached @p dsn.
inline void
pg_note_reached(std::string const &dsn) {
    pg_reached_dsns().insert(dsn);
}

/// Whether a connection of this process reached @p dsn before.
[[nodiscard]] inline bool
pg_reached_before(std::string const &dsn) {
    return pg_reached_dsns().count(dsn) != 0;
}

/**
 * @brief Attempt to connect a database to @p dsn (default `QB_PG_DSN`). Returns true on
 * success, the DSN then noted as reached (@ref pg_note_reached); never throws — the caller decides what a false
 * return means.
 */
template <typename Db = qb::pg::tcp::database>
[[nodiscard]] bool
pg_try_connect(Db &db, const std::string &dsn = dsn_tcp_string()) {
    qb::io::async::init();
    const bool ok = static_cast<bool>(qb::io::async::run_sync(db.connect(dsn)));
    if (ok)
        pg_note_reached(dsn);
    return ok;
}

/**
 * @brief Why @p db did not connect, in the client's own words: its `down_reason()` and the error it holds once a
 * `connect()` resolved false -- a connection refused, a time-out, an authentication method this build cannot answer
 * (a build without OpenSSL: neither MD5 nor SCRAM), a wrong password, a missing database, a role's connection limit
 * each read as themselves in a skip or a failure, never as "not reachable" alone; an error the server sent carries
 * its SQLSTATE.
 */
template <typename Db>
[[nodiscard]] std::string
pg_connect_error(Db const &db) {
    std::string why = std::string{qb::io::down_reason_name(db.down_reason())} + ": " + db.error().what();
    if (db.error().server_fields() != nullptr)
        why += " (SQLSTATE " + db.error().code + ")";
    return why;
}

/**
 * @brief The suite's one rule on a connect that failed (Huly QB-1283): a connect REFUSED BY THE NETWORK -- nothing
 * accepts a TCP connection at @p dsn's address within 2 s (refused, unreachable, no answer), or no socket file is at its
 * path -- says the daemon is not there: a skip. Any other failed connect is a failure: the server's error (a wrong
 * password, a missing database, a role's connection limit), or a sound server the client refuses -- but a build that
 * cannot answer the server's authentication (pg_build_cannot_answer()).
 */
[[nodiscard]] inline bool
pg_network_refused(std::string const &dsn) {
    try {
        const auto opts = qb::pg::connection_options::parse(dsn);
        if (opts.schema == "socket")
            return !std::filesystem::exists(opts.uri);
        qb::io::tcp::socket probe;
        return probe.connect(qb::io::uri{"tcp://" + opts.uri}, std::chrono::seconds(2)) != 0;
    } catch (...) {
        return false; // a string the client refuses is the suite's failure, never an absent daemon
    }
}

/// Whether this build cannot answer the authentication the server asked for -- a build without OpenSSL, a server that
/// asks for SCRAM or MD5: the build's capability, not the client's verdict on a sound server, and the one skip besides
/// the network's refusal (pg_network_refused()).
template <typename Db>
[[nodiscard]] bool
pg_build_cannot_answer(Db const &db) {
#ifndef QB_HAS_SSL
    return std::string{db.error().what()}.find("which this build cannot perform") != std::string::npos;
#else
    (void) db;
    return false;
#endif
}

/// What a fixture whose first connection to @p dsn failed prints after @ref kDaemonUnreachableSentinel: the DSN and
/// the client's own error.
template <typename Db>
[[nodiscard]] std::string
pg_unreachable(Db const &db, std::string const &dsn = dsn_tcp_string()) {
    return " (postgres at " + dsn + ": the client's connect failed -- " + pg_connect_error(db) + ")";
}

/// What a fixture whose connection to @p dsn failed while the server was there -- a connection of this process reached
/// it before, or the server answered this one with an error -- says in its failure.
template <typename Db>
[[nodiscard]] std::string
pg_lost(Db const &db, std::string const &dsn = dsn_tcp_string()) {
    const std::string said = pg_reached_before(dsn)
                                 ? ", which a connection of this process reached before, refused this one: the client's connect failed -- "
                                 : " answered the client's connect with an error: ";
    return "postgres at " + dsn + said + pg_connect_error(db);
}

} // namespace qb::pg::test

/**
 * In a fixture's `SetUp` (GTEST_SKIP and FAIL return from the function they are written in): @p db did not connect to
 * @p dsn. The suite's one rule: the sentinel -- the binary's daemon is unreachable, the binary Skipped -- only where the
 * network refused the connection (pg_network_refused()) and no connection of this process reached that DSN, or where
 * this build cannot answer the authentication the server asked for (pg_build_cannot_answer()); every other failed
 * connect is a FAILURE with the client's error -- a server's error, a sound server the client refuses (its own verdict:
 * `require_auth`, `channel_binding`), a daemon that went away mid-binary: the sentinel would hide each (Huly QB-1283).
 */
#define QB_PG_DAEMON_UNREACHABLE(db, dsn)                                                                          \
    do {                                                                                                           \
        if (::qb::pg::test::pg_reached_before(dsn)                                                                 \
            || !(::qb::pg::test::pg_network_refused(dsn) || ::qb::pg::test::pg_build_cannot_answer(db)))           \
            FAIL() << ::qb::pg::test::pg_lost((db), (dsn));                                                        \
        GTEST_SKIP() << ::qb::pg::test::kDaemonUnreachableSentinel << ::qb::pg::test::pg_unreachable((db), (dsn)); \
    } while (0)

namespace qb::pg::test {

/**
 * @brief Base fixture for pgsql integration tests. Derive and use `db_` in the test body.
 *
 * `SetUp()` connects-or-skips against `QB_PG_DSN`, the skip carrying the client's own error (QB_PG_DAEMON_UNREACHABLE,
 * in `SetUp`'s scope: required for the skip to take effect); fixtures that need a different DSN call
 * `pg_try_connect(*db_, dsn)` themselves and end the same way. The sentinel marks the whole BINARY skipped (and hides
 * any failure printed beside it): it is printed only where the binary's daemon is unreachable -- no connection of the
 * process reached that DSN --, never by an assertion, never for a second connection after the first one connected
 * and never once a connection of the process reached the DSN: each of those is a failure with its own message. A
 * derived `SetUp` returns after this one on `IsSkipped() || HasFatalFailure()`: FAIL() returned from this `SetUp`
 * alone, and the derived one would go on with a database that is not connected, a second failure after the first.
 */
class PgIntegrationTest : public ::testing::Test {
protected:
    std::unique_ptr<qb::pg::tcp::database> db_;

    void
    SetUp() override {
        db_ = std::make_unique<qb::pg::tcp::database>();
        if (!pg_try_connect(*db_))
            QB_PG_DAEMON_UNREACHABLE(*db_, dsn_tcp_string());
    }
};

} // namespace qb::pg::test

#endif // QBM_PGSQL_TESTS_SHARED_PG_INTEGRATION_FIXTURE_HPP
