/**
 * @file connection-lifecycle.cpp
 * @brief Integration tests for PostgreSQL connection lifecycle (live daemon required).
 *
 * Live-PG half of the legacy `test-connection.cpp`. Exercises the real handshake against a
 * `postgres:5432` daemon: connect (callback + coroutine), reconnect, queued-query teardown
 * on disconnect, the handshake-deadline timer's owned lifetime, connection pooling, and
 * invalid-credential rejection.
 *
 * All cases route through the shared skip-not-fail fixture (`PgIntegrationTest`): when the
 * daemon is unreachable the binary reports *Skipped*, never *Failed*. The DSN-parse cases
 * (pure logic) live in `unit/dsn/dsn-parse.cpp`; the dead-host timeout case lives in
 * `system/connection/connect-timeout.cpp`.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <memory>
#include <vector>
#include <qb/io/async.h>
#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/pg_pump.hpp"
#include "../../shared/test_config.hpp"
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"

using namespace qb::pg;
using qb::pg::test::dsn_tcp_string;
using qb::pg::test::PgIntegrationTest;

namespace {

/**
 * @brief Lifecycle fixture: a fresh, *unconnected* database per test.
 *
 * Unlike the base `PgIntegrationTest` (which connects `db_` in SetUp), several lifecycle
 * tests want to drive connect/disconnect/reconnect explicitly. SetUp here only probes that
 * the daemon is reachable (skip-not-fail) and then hands the test a disconnected `db_`.
 */
class ConnectionLifecycle : public ::testing::Test {
protected:
    std::unique_ptr<qb::pg::tcp::database> db_;

    void
    SetUp() override {
        // Reachability probe on a throwaway handle: skip (not fail) when PG is down.
        auto probe = std::make_unique<qb::pg::tcp::database>();
        if (!qb::pg::test::pg_try_connect(*probe))
            QB_PG_DAEMON_UNREACHABLE(*probe, qb::pg::test::dsn_tcp_string());
        probe->disconnect();
        db_ = std::make_unique<qb::pg::tcp::database>();
    }

    void
    TearDown() override {
        if (db_) {
            db_->disconnect();
            db_.reset();
        }
    }
};

} // namespace

// --------------------------------------------------------------------------------------
// Connect
// --------------------------------------------------------------------------------------

/// Callback/run_sync connect against the live server.
TEST_F(ConnectionLifecycle, ConnectSuccess) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    EXPECT_GT(db_->backend_pid(), 0) << "BackendKeyData PID must be captured at connect";
}

/**
 * @brief The handshake must actually have run SCRAM-SHA-256, with mutual auth satisfied.
 *
 * Every other case here proves only that the connection came up — and it comes up just the same
 * over cleartext or MD5. The method is picked by the server (`pg_hba.conf`) and the client
 * reports nothing about it, so a downgrade is completely silent: a client change that stopped
 * running SASL, or an `md5`/`password` line creeping into `pg_hba.conf`, would leave the whole
 * suite green while every login shipped the password in a form the modern method exists to avoid.
 *
 * `scram_authenticated()` is `true` only when a SASL/SCRAM-SHA-256 exchange completed AND the
 * server's `AuthenticationSASLFinal` ServerSignature verified — i.e. the server proved it knew
 * the password too, which is the half an impersonating peer cannot fake.
 *
 * Hard failure by design. A server deliberately configured for another method is a legitimate
 * setup but it is NOT one this assertion can tell apart from a regression, and skipping on
 * `false` would make the guard vanish in exactly the case it exists for. Operators running such
 * a server set `QB_PG_AUTH_NOT_SCRAM=1` to state so explicitly.
 */
TEST_F(ConnectionLifecycle, HandshakeUsesScramSha256WithMutualAuth) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    if (std::getenv("QB_PG_AUTH_NOT_SCRAM") != nullptr) {
        EXPECT_FALSE(db_->scram_authenticated()) << "QB_PG_AUTH_NOT_SCRAM is set, yet the handshake DID run SCRAM — "
                                                    "unset it so this case can guard the real configuration";
        GTEST_SKIP() << "QB_PG_AUTH_NOT_SCRAM set: this server is configured for a non-SCRAM method";
    }

    EXPECT_TRUE(db_->scram_authenticated())
        << "the connection to " << dsn_tcp_string()
        << " came up WITHOUT a verified SCRAM-SHA-256 exchange. Either the client stopped running SASL, or the server's "
           "pg_hba.conf no longer requires scram-sha-256 for this role. Both are silent to every other test in this suite.";

    // A reconnect must renegotiate from scratch, not inherit the previous session's verdict.
    db_->disconnect();
    db_->prepare_reconnect();
    EXPECT_FALSE(db_->scram_authenticated()) << "the SCRAM verdict must be per-session; it survived disconnect() and prepare_reconnect()";
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    EXPECT_TRUE(db_->scram_authenticated()) << "the re-handshake did not run SCRAM";
}

/**
 * @brief PostgreSQL itself, the FIRST link of a database: the server completes the SCRAM exchange -- the client verified
 *        its signature --, then refuses the startup (3D000, a database that does not exist). `connect()` answers false,
 *        the connection is down, and the observers read false: the exchange lived exactly as long as its link (Huly
 *        QB-1286).
 */
TEST_F(ConnectionLifecycle, AStartupRefusedAfterAFinishedExchangeLeavesNothingAuthenticated) {
    if (std::getenv("QB_PG_AUTH_NOT_SCRAM") != nullptr)
        GTEST_SKIP() << "QB_PG_AUTH_NOT_SCRAM set: this server is configured for a non-SCRAM method";
    auto options     = qb::pg::connection_options::parse(dsn_tcp_string());
    options.database = "qb_pgsql_no_such_database";
    const bool up    = qb::io::async::run_sync(db_->connect(options));
    EXPECT_FALSE(up);
    EXPECT_EQ(db_->state(), qb::io::connection_state::down);
    EXPECT_NE(std::string{db_->error().what()}.find("does not exist"), std::string::npos) << db_->error().what();
    EXPECT_FALSE(db_->scram_authenticated()) << "connect() answered false, the connection is down, and the observer reads a finished exchange";
    EXPECT_FALSE(db_->used_channel_binding());
}

/// `co_await connect()` on a spawned task (libev + coro_scheduler).
TEST_F(ConnectionLifecycle, ConnectSuccess_Coroutine) {
    bool ok  = false;
    int  pid = 0;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        ok  = co_await db_->connect(dsn_tcp_string());
        pid = db_->backend_pid();
    }());
    ASSERT_TRUE(ok);
    EXPECT_GT(pid, 0);
}

// --------------------------------------------------------------------------------------
// Invalid credentials (de-masked: assert the rejection, surface the skip reason)
// --------------------------------------------------------------------------------------

/**
 * @brief A wrong-password DSN must be rejected by SCRAM/MD5 auth.
 *
 * If the server's `pg_hba.conf` uses `trust` for the test role the wrong password is
 * *accepted*; that is a server-config artifact, not a client bug, so we skip with a clear
 * message unless the operator pinned a known-bad DSN via `QB_PG_INVALID_DSN`.
 */
TEST_F(ConnectionLifecycle, ConnectWithInvalidCredentials) {
    auto       invalid_db = std::make_unique<qb::pg::tcp::database>();
    const bool connected  = qb::io::async::run_sync(invalid_db->connect(qb::pg::test::dsn_invalid_auth_string()));

    if (connected) {
        if (std::getenv("QB_PG_INVALID_DSN") == nullptr) {
            GTEST_SKIP() << "Server accepted the default wrong-password DSN (likely `trust` "
                            "in pg_hba). Set QB_PG_INVALID_DSN to a DSN that must fail auth.";
        }
        FAIL() << "QB_PG_INVALID_DSN was accepted; it must fail authentication.";
    }
    ASSERT_FALSE(connected);
}

// --------------------------------------------------------------------------------------
// Reconnect
// --------------------------------------------------------------------------------------

/// Disconnect then prepare_reconnect()+connect() must succeed on a fresh backend.
TEST_F(ConnectionLifecycle, ReconnectAfterDisconnect) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    const int first_pid = db_->backend_pid();
    EXPECT_GT(first_pid, 0);

    db_->disconnect();
    db_->prepare_reconnect();

    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    const int second_pid = db_->backend_pid();
    EXPECT_GT(second_pid, 0) << "BackendKeyData PID must be captured on the reconnect";
    // A genuine re-handshake lands on a new backend process.
    EXPECT_NE(second_pid, first_pid) << "reconnect must land on a new backend process";
    auto status = db_->execute("SELECT 1", discard_query, discard_error).await();
    EXPECT_TRUE(status) << "query on the reconnected session failed";
}

/**
 * @brief Client-supplied startup options (set_startup_option / application_name) are sent in the
 *        StartupMessage and applied by the server.
 *
 * Regression for the formerly-dead `client_opts_` path: create_startup_message iterated it but no
 * public API ever wrote it, so only USER+DATABASE were ever sent. With the new setters, a custom
 * application_name + a GUC (datestyle) round-trip back through `SHOW`. Options must be registered
 * BEFORE connect() (serialized at handshake). A fresh db is used so the option set is pristine.
 */
TEST_F(ConnectionLifecycle, ClientStartupOptionsAreSentAndApplied) {
    auto db = std::make_unique<qb::pg::tcp::database>();
    db->application_name("qbm_pgsql_startup_opt_test").set_startup_option("datestyle", "ISO, MDY");
    ASSERT_EQ(db->startup_options().at("application_name"), "qbm_pgsql_startup_opt_test");

    ASSERT_TRUE(qb::pg::test::pg_try_connect(*db))
        << "a connection with startup options did not connect where the fixture's probe did: " << qb::pg::test::pg_connect_error(*db);

    std::string app, datestyle;
    bool        ok = qb::io::async::run_sync([&]() -> qb::io::async::task<bool> {
        auto a = co_await db->execute("SHOW application_name");
        auto d = co_await db->execute("SHOW datestyle");
        if (!a.ok() || !d.ok() || a.result().size() != 1u || d.result().size() != 1u)
            co_return false;
        app       = a.result()[0][0].as<std::string>();
        datestyle = d.result()[0][0].as<std::string>();
        co_return true;
    }());

    EXPECT_TRUE(ok) << "SHOW of the startup-set GUCs failed";
    EXPECT_EQ(app, "qbm_pgsql_startup_opt_test") << "application_name startup option was not applied";
    EXPECT_EQ(datestyle, "ISO, MDY") << "datestyle startup option was not applied";
}

/**
 * @brief A protocol option (`_pq_.`) the server does not know leaves the session usable: PostgreSQL names it in a
 *        NegotiateProtocolVersion and goes on without it, and so does this client (Huly QB-1378).
 */
TEST_F(ConnectionLifecycle, AProtocolOptionTheServerDoesNotKnowLeavesTheSessionUsable) {
    auto db = std::make_unique<qb::pg::tcp::database>();
    db->set_startup_option("_pq_.qbm_pgsql_unknown", "on");
    ASSERT_TRUE(qb::pg::test::pg_try_connect(*db)) << qb::pg::test::pg_connect_error(*db);
    const auto one = qb::io::async::run_sync(db->execute("SELECT 1"));
    ASSERT_TRUE(one.ok());
    EXPECT_EQ(one.result()[0][0].as<int>(), 1);
    db->disconnect();
}

/**
 * @brief A bare connect() after disconnect() re-handshakes on a fresh backend.
 *
 * Ground-truthed against PostgreSQL 18: `connect()` routes through the async connector, which
 * opens a brand-new socket and drives a full startup handshake regardless of the prior
 * `disconnect()` (whose `dispose()` is undone by the input layer's `start()` on the new fd).
 * So a bare reconnect IS usable — it lands on a new backend PID and queries succeed.
 *
 * `prepare_reconnect()` (see ReconnectAfterDisconnect) is the *recommended* hygiene call: it
 * also resets the in/out buffers, closes the stale fd, and clears the per-backend
 * ParameterStatus cache. It is not a hard precondition for the connector to re-handshake.
 *
 * (This case previously asserted the opposite — that a bare reconnect must be UNUSABLE. That
 * was a false contract: it only ever "passed" because the second StartupMessage echoed the
 * server-reported read-only `server_version` parameter back to the server, which aborted the
 * handshake with SQLSTATE 55P02. That framework bug is fixed; the bare reconnect now works.)
 */
TEST_F(ConnectionLifecycle, ReconnectWithoutPrepareReconnectIsUsable) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    const int first_pid = db_->backend_pid();
    EXPECT_GT(first_pid, 0);
    // A query queued and never flushed when the connection goes (Huly QB-202): disconnect() fails
    // it, but its bytes stayed in the output buffer, and the bare reconnect below sent them ahead of
    // the StartupMessage -- the server refused the connection as an invalid startup packet.
    bool queued_failed = false;
    (void) db_->execute(
        "SELECT 42", [](transaction &, results) { ADD_FAILURE() << "a query queued at the disconnect must not succeed"; },
        [&](error::db_error const &) { queued_failed = true; });
    db_->disconnect();
    EXPECT_TRUE(queued_failed) << "disconnect() must fail the queued query";

    // No prepare_reconnect(): the connector still opens a fresh socket and re-handshakes.
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string()))) << "bare connect() after disconnect() failed to re-handshake";
    const int second_pid = db_->backend_pid();
    EXPECT_GT(second_pid, 0) << "BackendKeyData PID must be captured on the bare reconnect";
    EXPECT_NE(second_pid, first_pid) << "a genuine re-handshake must land on a new backend process";

    int  decoded = -1;
    auto status  = db_->execute(
                          "SELECT 1",
                          [&](transaction &, results r) {
                             ASSERT_EQ(r.size(), 1u);
                             decoded = r[0][0].as<int>();
                          },
                          discard_error)
                       .await();
    EXPECT_TRUE(static_cast<bool>(status)) << "query on the bare-reconnected session failed";
    EXPECT_EQ(decoded, 1);
}

/**
 * @brief A new session starts with an empty prepared-statement cache, however it was reached.
 *
 * Prepared statements belong to the backend session: the new backend a reconnect lands on has none.
 * `prepare_reconnect()` cleared the cache, but a bare `connect()` after `disconnect()` -- a supported
 * path -- kept it: an `execute(name)` of a statement the old backend held then passed the client's
 * check, was sent, and failed on the server with 26000 (`invalid_sql_statement_name`), counted as a
 * cache HIT. It must be refused client-side, as a miss, before any byte is sent, and preparing the
 * name again must work (Huly QB-1095).
 */
TEST_F(ConnectionLifecycle, ABareReconnectStartsWithAnEmptyStatementCache) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    ASSERT_TRUE(db_->prepare("qb_stale_stmt", "SELECT 7", type_oid_sequence{}, discard_prepare, discard_error).await());
    db_->disconnect();
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    const auto     before = db_->stats();
    sqlstate::code seen   = sqlstate::unknown_code;
    const bool     ok     = static_cast<bool>(db_->execute(
                                                     "qb_stale_stmt", params{},
                                                     [](transaction &, results) { ADD_FAILURE() << "a statement of the old backend ran"; },
                                                     [&](error::db_error const &e) { seen = e.sqlstate; })
                                                  .await());
    EXPECT_FALSE(ok);
    EXPECT_NE(seen, sqlstate::invalid_sql_statement_name) << "the stale name was sent to the new backend (26000)";
    EXPECT_EQ(db_->stats().prepared_misses, before.prepared_misses + 1) << "a stale name is a miss, refused before the wire";
    EXPECT_EQ(db_->stats().prepared_hits, before.prepared_hits);

    int decoded = -1;
    ASSERT_TRUE(db_->prepare("qb_stale_stmt", "SELECT 8", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(
        db_->execute(
               "qb_stale_stmt", params{}, [&](transaction &, results r) { decoded = r.size() == 1u ? r[0][0].as<int>() : -1; }, discard_error)
            .await());
    EXPECT_EQ(decoded, 8);
}

// --------------------------------------------------------------------------------------
// Disconnect drains the whole queue
// --------------------------------------------------------------------------------------

/**
 * @brief disconnect() must fail EVERY outstanding query, not just the in-flight one.
 *
 * Regression: on(disconnected) only failed `_current_query`; queries queued behind it had
 * their error callback skipped, so a pipelined caller's awaiter would suspend forever.
 * `fail_all_pending()` now drains the whole queue. Each of the three error callbacks must
 * fire, and each must carry a non-empty error. Uses the bounded `pump_until` helper so a
 * regression fails fast with a diagnostic rather than spinning.
 */
TEST_F(ConnectionLifecycle, DisconnectFailsAllQueuedQueries) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    int  errors       = 0;
    int  with_message = 0;
    auto on_ok        = [](transaction &, results) {
    };
    auto on_err = [&](error::db_error const &e) {
        ++errors;
        if (std::string(e.what()).size() > 0)
            ++with_message;
    };

    // First query parks the server; the next two queue behind it.
    db_->execute("SELECT pg_sleep(3)", on_ok, on_err);
    db_->execute("SELECT 1", on_ok, on_err);
    db_->execute("SELECT 2", on_ok, on_err);

    // Pump once so the first query is actually sent and in flight.
    qb::io::async::run(EVRUN_NOWAIT);

    // Drop the connection while all three are outstanding.
    db_->disconnect();

    // All three error callbacks must fire (was 1 before fail_all_pending).
    const bool all_failed = qb::pg::test::pump_until([&] { return errors >= 3; }, std::chrono::seconds(30));
    EXPECT_TRUE(all_failed) << "only " << errors << "/3 queued queries were failed on disconnect";
    EXPECT_EQ(errors, 3);
    EXPECT_EQ(with_message, errors) << "each failed query must carry an error message";
}

TEST_F(ConnectionLifecycle, DisconnectInsideSuccessCallbackCompletesOnce) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    int success_calls = 0;
    int error_calls   = 0;
    int queued_errors = 0;
    db_->execute(
        "SELECT 1",
        [&](transaction &, results) {
            ++success_calls;
            db_->disconnect();
        },
        [&](error::db_error const &) { ++error_calls; });
    db_->execute(
        "SELECT 2", [](transaction &, results) { ADD_FAILURE() << "queued query ran after disconnect"; },
        [&](error::db_error const &) { ++queued_errors; });

    EXPECT_TRUE(qb::pg::test::pump_until([&] { return success_calls != 0; }, std::chrono::seconds(30)));
    EXPECT_EQ(success_calls, 1);
    EXPECT_EQ(error_calls, 0);
    EXPECT_EQ(queued_errors, 1);
    EXPECT_FALSE(db_->is_connection_alive());
}

TEST_F(ConnectionLifecycle, DisconnectInsideErrorCallbackCompletesOnce) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    int success_calls = 0;
    int error_calls   = 0;
    int queued_errors = 0;
    db_->execute(
        "SELECT 1 / 0", [&](transaction &, results) { ++success_calls; },
        [&](error::db_error const &) {
            ++error_calls;
            db_->disconnect();
        });
    db_->execute(
        "SELECT 2", [](transaction &, results) { ADD_FAILURE() << "queued query ran after disconnect"; },
        [&](error::db_error const &) { ++queued_errors; });

    EXPECT_TRUE(qb::pg::test::pump_until([&] { return error_calls != 0; }, std::chrono::seconds(30)));
    EXPECT_EQ(success_calls, 0);
    EXPECT_EQ(error_calls, 1);
    EXPECT_EQ(queued_errors, 1);
    EXPECT_FALSE(db_->is_connection_alive());
}

TEST_F(ConnectionLifecycle, DisconnectInsideChainedThenKeepsParentAlive) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    int then_calls    = 0;
    int queued_errors = 0;
    db_->begin([&](transaction &tr) {
        tr.then([&](transaction &) {
            ++then_calls;
            db_->disconnect();
        });
    });
    db_->execute(
        "SELECT 2", [](transaction &, results) { ADD_FAILURE() << "queued query ran after disconnect"; },
        [&](error::db_error const &) { ++queued_errors; });

    EXPECT_TRUE(qb::pg::test::pump_until([&] { return then_calls != 0; }, std::chrono::seconds(30)));
    EXPECT_EQ(then_calls, 1);
    EXPECT_EQ(queued_errors, 1);
    EXPECT_FALSE(db_->is_connection_alive());
}

TEST_F(ConnectionLifecycle, DisconnectInsideChainedErrorKeepsParentAlive) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));

    int chain_errors  = 0;
    int queued_errors = 0;
    db_->begin([&](transaction &tr) {
        tr.execute(
              "SELECT 1 / 0", [](transaction &, results) { ADD_FAILURE() << "invalid SQL succeeded"; }, [](error::db_error const &) {})
            .error([&](error::db_error const &) {
                ++chain_errors;
                db_->disconnect();
            });
    });
    db_->execute(
        "SELECT 2", [](transaction &, results) { ADD_FAILURE() << "queued query ran after disconnect"; },
        [&](error::db_error const &) { ++queued_errors; });

    EXPECT_TRUE(qb::pg::test::pump_until([&] { return chain_errors != 0; }, std::chrono::seconds(30)));
    EXPECT_EQ(chain_errors, 1);
    EXPECT_EQ(queued_errors, 1);
    EXPECT_FALSE(db_->is_connection_alive());
}

// --------------------------------------------------------------------------------------
// Handshake deadline timer is owned (no UAF after destroy)
// --------------------------------------------------------------------------------------

/**
 * @brief The handshake-deadline timer must not outlive the Database.
 *
 * The deadline used to be scheduled with a self-deleting heap `Timeout` decoupled from the
 * Database lifetime: after a successful connect the timer stayed pending for the whole
 * timeout window; destroying the Database within it (the normal case) left the timer to fire
 * against a freed `this` (use-after-free). It is now an owned ScopedTimeout member, cancelled
 * on destruction. This hands a socket already connected to a Database with an hour's deadline, destroys
 * the Database, then counts what is registered with the loop: a timer left behind is still there, an hour
 * before it falls. Handed over, not dialled: the connector's own deadline stays registered to its end after a
 * connect that succeeded, and would be counted. Three times: a timer that SetUp()'s own connection left behind
 * falls meanwhile, and hides one or two.
 */
TEST_F(ConnectionLifecycle, DeadlineTimerCancelledOnDestroy) {
    const auto registered = [] {
        return qb::io::async::listener::current.size();
    };
    auto              opts   = qb::pg::connection_options::parse(dsn_tcp_string());
    const auto        colon  = opts.uri.rfind(':');
    const std::string host   = opts.uri.substr(0, colon);
    const auto        port   = static_cast<std::uint16_t>(colon == std::string::npos ? 5432 : std::stoi(opts.uri.substr(colon + 1)));
    const std::size_t before = registered();
    std::size_t       live   = 0;
    opts.connect_timeout     = std::chrono::hours(1);
    for (int round = 0; round < 3; ++round) {
        qb::io::tcp::socket opened;
        ASSERT_EQ(opened.connect_v4(host, port), 0) << "no transport to " << opts.uri;
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(opts, std::move(opened))));
        EXPECT_GT(db->backend_pid(), 0);
        live = registered();
    } // Database destroyed here; the owned ScopedTimeout is cancelled with it.

    // Below what a live connection made it too: the count sees one.
    EXPECT_TRUE(qb::pg::test::pump_until([&] { return registered() <= before && registered() < live; }, std::chrono::seconds(30)))
        << "registered with the loop: " << before << " before the Databases, " << live << " with one connected, " << registered()
        << " once they were destroyed";
}

// --------------------------------------------------------------------------------------
// Connection pool (decoded value asserted, not just status)
// --------------------------------------------------------------------------------------

/**
 * @brief Multiple concurrent connections, each verified by a decoded `SELECT 1` == 1.
 *
 * Strengthened: the legacy non-coro test only asserted `ASSERT_TRUE(status)` and never the
 * decoded value. Each pooled connection now returns the integer `1`.
 */
TEST_F(ConnectionLifecycle, ConnectionPool) {
    constexpr int                                       num_connections = 5;
    std::vector<std::unique_ptr<qb::pg::tcp::database>> connections;
    connections.reserve(num_connections);

    for (int i = 0; i < num_connections; ++i) {
        auto conn = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(conn->connect(dsn_tcp_string()))) << "pool connection " << i << " failed to connect";
        connections.push_back(std::move(conn));
    }

    for (std::size_t i = 0; i < connections.size(); ++i) {
        int  decoded = -1;
        auto status  = connections[i]
                           ->execute(
                               "SELECT 1",
                               [&](transaction &, results res) {
                                  ASSERT_EQ(res.size(), 1u);
                                  decoded = res[0][0].as<int>();
                               },
                               discard_error)
                           .await();
        ASSERT_TRUE(status) << "pool connection " << i << " query failed";
        EXPECT_EQ(decoded, 1) << "pool connection " << i << " decoded wrong value";
    }
}

/// Pool scenario driven entirely through coroutines: connect + query, decoded == 1.
TEST_F(ConnectionLifecycle, ConnectionPool_Coroutine) {
    constexpr int num_connections = 5;
    int           ok_count        = 0;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        for (int i = 0; i < num_connections; ++i) {
            auto conn = std::make_unique<qb::pg::tcp::database>();
            if (!co_await conn->connect(dsn_tcp_string()))
                co_return;
            auto reply = co_await conn->query("SELECT 1");
            if (reply.ok() && reply.result().size() == 1 && reply.result()[0][0].as<int>() == 1)
                ++ok_count;
        }
    }());
    EXPECT_EQ(ok_count, num_connections) << "only " << ok_count << "/" << num_connections
                                         << " coroutine pool connections "
                                            "returned the decoded value 1";
}

// --------------------------------------------------------------------------------------
// Disconnect ends the server backend (Huly QB-1060)
// --------------------------------------------------------------------------------------

/**
 * @brief After disconnect(), the server reads EOF and its backend exits -- while the Database
 *        object is still alive.
 *
 * qb-io's standalone dispose() used to leave the socket untouched: the backend kept running
 * until the Database was destroyed. Since QB-1060 a disconnect the object asked for shuts the
 * sending side down (the descriptor stays until destruction or the next connect), so the
 * backend sees EOF and leaves pg_stat_activity. The bound is the server's reaction to an EOF on
 * an idle connection -- milliseconds -- given a loaded host's margin; db_ is kept alive across
 * the whole check, since destroying it would close the socket on any qb.
 */
TEST_F(ConnectionLifecycle, DisconnectEndsTheServerBackend) {
    ASSERT_TRUE(qb::io::async::run_sync(db_->connect(dsn_tcp_string())));
    const int pid = db_->backend_pid();
    ASSERT_GT(pid, 0);

    auto observer = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::io::async::run_sync(observer->connect(dsn_tcp_string())));
    const auto count_sql = "SELECT count(*)::int FROM pg_stat_activity WHERE pid = " + std::to_string(pid);
    // How many times the backend is listed once `until` holds or 10 s have passed; -1 if the query fails.
    const auto listed = [&](int until) {
        return qb::io::async::run_sync([&]() -> qb::io::async::task<int> {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            for (;;) {
                auto       reply = co_await observer->query(count_sql);
                const auto count = reply.ok() && reply.result().size() == 1u ? reply.result()[0][0].as<int>() : -1;
                if (count == until || std::chrono::steady_clock::now() >= deadline)
                    co_return count;
                co_await qb::io::async::sleep(std::chrono::milliseconds(20));
            }
        }());
    };
    ASSERT_EQ(listed(1), 1) << "the backend of the connected Database must be listed";

    db_->disconnect();
    EXPECT_EQ(listed(0), 0) << "backend " << pid << " still listed 10 s after Database::disconnect(): the socket was not ended";
    ASSERT_TRUE(db_) << "the Database outlives the check";
    observer->disconnect();
}

/**
 * @brief PostgreSQL's own start-up is admitted whole by libpq's rule (Huly QB-1286): its authentication requests, then
 *        after AuthenticationOk its ParameterStatus messages, its BackendKeyData and its ReadyForQuery. The session is
 *        ready, and what those messages carry is applied.
 */
TEST_F(ConnectionLifecycle, AServersStartUpIsAdmittedWholeByTheStartUpsRule) {
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(dsn_tcp_string()))) << db.error().what();
    EXPECT_EQ(db.state(), qb::io::connection_state::ready);
    EXPECT_NE(db.backend_pid(), 0) << "its BackendKeyData was not applied";
    EXPECT_TRUE(db.parameter_status("server_version").has_value()) << "its ParameterStatus messages were not applied";
    EXPECT_GE(db.server_version(), 100000);
    db.disconnect();
}

/**
 * @brief A login event trigger that listens and notifies has a NotificationResponse sent before the first ReadyForQuery
 *        (PostgreSQL 17 and later): the session is ready, and the notification and the notice are delivered. The trigger
 *        stands in a database of its own, dropped at the end: no other session logs in through it.
 */
TEST_F(ConnectionLifecycle, ANotificationALoginEventTriggerSendsIsDelivered) {
    qb::pg::tcp::database admin;
    ASSERT_TRUE(qb::io::async::run_sync(admin.connect(dsn_tcp_string()))) << admin.error().what();
    if (admin.server_version() < 170000 || admin.parameter_status("is_superuser").value_or("off") != "on")
        GTEST_SKIP() << "a login event trigger needs PostgreSQL 17 and a superuser: server " << admin.server_version();
    const auto done = [](qb::pg::tcp::database &db, std::string const &sql) {
        auto reply = qb::io::async::run_sync(db.query(sql));
        EXPECT_TRUE(reply.ok()) << sql << ": " << reply.error().what();
        return reply.ok();
    };
    const std::string name = "qb_login_" + std::to_string(admin.backend_pid());
    std::string       dsn  = dsn_tcp_string();
    const auto        from = dsn.find('['), to = dsn.find(']', from);
    ASSERT_NE(to, std::string::npos) << "the DSN names no database: " << dsn;
    dsn.replace(from + 1, to - from - 1, name);

    ASSERT_TRUE(done(admin, "CREATE DATABASE " + name + " TEMPLATE template0"));
    {
        qb::pg::tcp::database owner;
        EXPECT_TRUE(qb::io::async::run_sync(owner.connect(dsn))) << owner.error().what();
        const bool triggered =
            done(owner, "CREATE FUNCTION at_login() RETURNS event_trigger LANGUAGE plpgsql AS $$ BEGIN "
                        "EXECUTE 'LISTEN greetings'; PERFORM pg_notify('greetings', 'hello'); RAISE NOTICE 'welcome'; END $$")
            && done(owner, "CREATE EVENT TRIGGER at_login ON login EXECUTE FUNCTION at_login()");
        owner.disconnect();

        qb::pg::tcp::notify_cb_consumer db;
        std::vector<std::string>        heard;
        int                             notices = 0;
        db.on_notify([&heard](qb::pg::notification &&n) { heard.push_back(n.channel + ": " + n.payload); });
        db.on_notice([&notices](qb::pg::notice const &) { ++notices; });
        if (triggered) {
            EXPECT_TRUE(qb::io::async::run_sync(db.connect(dsn))) << db.error().what();
            EXPECT_TRUE(qb::pg::test::pump_until([&heard] { return !heard.empty(); })) << "the notification was not delivered";
            EXPECT_EQ(heard, std::vector<std::string>{"greetings: hello"});
            EXPECT_EQ(notices, 1);
        }
        db.disconnect();
    }
    EXPECT_TRUE(done(admin, "DROP DATABASE " + name + " WITH (FORCE)"));
    admin.disconnect();
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
