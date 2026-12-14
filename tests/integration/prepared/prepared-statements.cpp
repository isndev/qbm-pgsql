/**
 * @file integration/prepared/prepared-statements.cpp
 * @brief Live-PostgreSQL integration tests for prepared-statement functionality.
 *
 * Exercises the full prepared-statement lifecycle against a live `postgres:5432`
 * (DSN from `QB_PG_DSN`, default `tcp://test:test@localhost:5432[test]`):
 *
 * - Parse/Bind/Execute round-trips with text, integer, boolean and NULL parameters.
 * - The success-callback-only and coroutine (`co_await`) overloads of `prepare`/`execute`.
 * - Wire-level guard rails (Parse rejects >32767 parameter types) and server-reported
 *   error paths (bind-arity → `08P01`, missing/DEALLOCATE'd statement → `26000`,
 *   nonexistent relation at execute time → `42P01`).
 * - `prepare_file` from a writable temp dir (callback, success-only, discard, and the
 *   throwing non-existent-file path).
 * - The bounded statement cache closes what it evicts on the server: `pg_prepared_statements`
 *   after N+1 prepares, re-preparing an evicted name, `prepared_cache_capacity()` (Huly QB-207).
 * - A stale cached plan (Huly QB-114): the statement re-prepared and the execution whose Bind was
 *   refused retried, a column type change read with its new type, the error left to the caller inside
 *   a block, and a 0A000 that the execution raises after BindComplete neither replayed nor re-prepared.
 * - Statement reuse, batch prepare+execute, SELECTs (LIKE filter, empty result set),
 *   large result sets, and SQL-level transaction visibility (COMMIT / ROLLBACK).
 *
 * Down-daemon policy: derives from `qb::pg::test::PgIntegrationTest`, which connects
 * or `GTEST_SKIP()`s — it never hard-fails on an unreachable database.
 *
 * The pure-logic `PreparedStorage` LRU / `NameCache` unit tests live in
 * `unit/prepared/prepared-storage-lru.cpp`; the prepared-vs-adhoc timing comparison
 * lives in `benchmark/wire/prepared-throughput-bench.cpp`. This file is integration-only
 * and asserts correctness (rows / decoded values / exact SQLSTATE), never wall-clock time.
 *
 * @see qb::pg::detail::Transaction::prepare
 * @see qb::pg::detail::Transaction::execute
 * @see qb::pg::detail::PreparedQuery
 * @see qb::pg::detail::QueryParams (aliased as qb::pg::params)
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *         http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/async/coroutine/utils.h>
#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/pg_pump.hpp"
#include "../../shared/test_config.hpp"
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.hpp"

using namespace qb::pg;
using namespace qb::pg::detail;

namespace {

/**
 * @brief Integration fixture for prepared-statement tests.
 *
 * Inherits the connect-or-skip contract from `qb::pg::test::PgIntegrationTest` (never
 * `ASSERT_TRUE(connect)`), then provisions a fresh `TEMP` working table. The TEMP table
 * is dropped with the session, so even a mid-test crash leaves no residue. We additionally
 * `DROP` it in `TearDown` for tests that recreate it with a different schema.
 */
class PreparedStatementsIntegration : public qb::pg::test::PgIntegrationTest {
protected:
    void
    SetUp() override {
        // Connect-or-skip (GTEST_SKIP in the base when the daemon is unreachable).
        PgIntegrationTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;

        auto status = db_->execute("CREATE TEMP TABLE test_prepared (id SERIAL PRIMARY KEY, value TEXT)", discard_query, discard_error).await();
        ASSERT_TRUE(status) << "Failed to create TEMP table test_prepared";
    }

    void
    TearDown() override {
        // The TEMP table dies with the session; this DROP keeps the (shared-lock) session
        // tidy between tests that recreate test_prepared with a different schema. Skip when
        // the daemon was unreachable or SetUp failed (a base SetUp that failed never
        // connected) -- db_ exists but is not connected (Huly QB-1283).
        if (db_ && !IsSkipped() && !HasFatalFailure())
            (void) db_->execute("DROP TABLE IF EXISTS test_prepared", discard_query, discard_error).await();
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Prepare lifecycle: basic, callback-only, coroutine
// ---------------------------------------------------------------------------

/**
 * @brief A basic prepared statement can be created successfully.
 */
TEST_F(PreparedStatementsIntegration, BasicPrepare) {
    auto status =
        db_->prepare("test_prepare", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{}, discard_prepare, discard_error)
            .await();
    ASSERT_TRUE(status);
}

/**
 * @brief A Parse with more parameter types than the int16 count field can hold must be
 *        rejected client-side, not desynchronize the wire stream.
 *
 * The Parse message encodes the parameter-type count as an int16 while writing every OID
 * entry. >32767 types would truncate the count but still emit all entries. `ParseQuery::is_valid()`
 * rejects it (the Parse-side twin of the Bind guard), so it surfaces as a clean error and the
 * connection stays usable.
 */
TEST_F(PreparedStatementsIntegration, PrepareRejectsTooManyParamTypes) {
    type_oid_sequence too_many(static_cast<std::size_t>(std::numeric_limits<smallint>::max()) + 1, oid::int4); // 32768 > 32767
    auto              status = db_->prepare("too_many_param_types", "SELECT 1", std::move(too_many), discard_prepare, discard_error).await();
    EXPECT_FALSE(status);

    // The connection must still be usable afterwards (it was never corrupted): a real
    // round-trip, not just a status bool.
    bool round_trip_ok = false;
    auto ok            = db_->execute(
                                "SELECT 1",
                                [&round_trip_ok](Transaction &, results r) {
                         ASSERT_EQ(r.size(), 1U);
                         EXPECT_EQ(r[0][0].as<int>(), 1);
                         round_trip_ok = true;
                                },
                                [](error::db_error const &e) { ADD_FAILURE() << "post-rejection SELECT 1 failed: " << e.what(); })
                             .await();
    EXPECT_TRUE(ok);
    EXPECT_TRUE(round_trip_ok);
}

/**
 * @brief The success-callback-only prepare overload (no on_error) instantiates and runs.
 *
 * Regression: the 4-arg overload forwarded its named `type_oid_sequence&&` parameter as an
 * lvalue into the 5-arg prepare, which was ill-formed — the API simply did not compile when
 * used. This forces its instantiation and verifies the prepared statement is usable.
 */
TEST_F(PreparedStatementsIntegration, PrepareSuccessCallbackOnly) {
    bool prepared = false;
    auto status   = db_->prepare("test_prepare_success_only", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text},
                                 [&prepared](Transaction &, PreparedQuery const &q) {
                                   EXPECT_EQ(q.name, "test_prepare_success_only");
                                   prepared = true;
                                 })
                        .await();
    ASSERT_TRUE(status);
    ASSERT_TRUE(prepared);

    // It must be executable.
    bool inserted = false;
    ASSERT_TRUE(db_->execute(
                       "test_prepare_success_only", params{std::string("cb_only")}, [&inserted](Transaction &, results) { inserted = true; },
                       [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                    .await());
    ASSERT_TRUE(inserted);
}

// ---------------------------------------------------------------------------
// Prepare + execute (callback, coroutine-verify, full-coroutine)
// ---------------------------------------------------------------------------

/**
 * @brief A prepared statement executed multiple times with different parameter values
 *        stores each row; verified with exact decoded values via the callback path.
 */
TEST_F(PreparedStatementsIntegration, PrepareAndExecute) {
    ASSERT_TRUE(db_->prepare("test_prepare", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text}, discard_prepare,
                             discard_error)
                    .await());
    ASSERT_TRUE(db_->execute("test_prepare", params{std::string("test1")}, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("test_prepare", params{std::string("test2")}, discard_query, discard_error).await());

    bool verify_success = false;
    auto status         = db_->execute(
                                 "SELECT value FROM test_prepared ORDER BY id",
                                 [&verify_success](Transaction &, results result) {
                             ASSERT_EQ(result.size(), 2U);
                             EXPECT_EQ(result[0][0].as<std::string>(), "test1");
                             EXPECT_EQ(result[1][0].as<std::string>(), "test2");
                             verify_success = true;
                                 },
                                 [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify data: " << e.what(); })
                              .await();
    ASSERT_TRUE(status);
    ASSERT_TRUE(verify_success);
}

/**
 * @brief Same inserts as PrepareAndExecute; row check via `co_await query()` (spawned task).
 *        Surfaces the reply error and asserts exact decoded values per row.
 */
TEST_F(PreparedStatementsIntegration, PrepareAndExecute_CoroutineVerify) {
    ASSERT_TRUE(db_->prepare("test_prepare_coro", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text},
                             discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->execute("test_prepare_coro", params{std::string("c1")}, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("test_prepare_coro", params{std::string("c2")}, discard_query, discard_error).await());

    bool        ok = false;
    std::string err;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        auto reply = co_await db_->query("SELECT value FROM test_prepared ORDER BY id");
        if (!reply.ok()) {
            err = reply.error().what();
            co_return;
        }
        const auto &rs = reply.result();
        if (rs.size() != 2U) {
            err = "expected 2 rows, got " + std::to_string(rs.size());
            co_return;
        }
        ok = rs[0][0].as<std::string>() == "c1" && rs[1][0].as<std::string>() == "c2";
    }());
    ASSERT_TRUE(ok) << err;
}

/**
 * @brief `prepare` + `execute` + `query` entirely through the coroutine (no-callback) path.
 */
TEST_F(PreparedStatementsIntegration, PrepareCoroExecutePreparedCoro) {
    bool        ok = false;
    std::string err;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        auto pr = co_await db_->prepare("prep_coro_only", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text});
        if (!pr) {
            err = "prepare failed: " + std::string(pr.error().what());
            co_return;
        }
        auto ex = co_await db_->execute("prep_coro_only", params{std::string("coro_prep")});
        if (!ex) {
            err = "execute failed: " + std::string(ex.error().what());
            co_return;
        }
        auto q = co_await db_->query("SELECT value FROM test_prepared WHERE value = 'coro_prep'");
        if (!q.ok()) {
            err = "select failed: " + std::string(q.error().what());
            co_return;
        }
        if (q.result().size() != 1U) {
            err = "expected 1 row, got " + std::to_string(q.result().size());
            co_return;
        }
        ok = q.result()[0][0].as<std::string>() == "coro_prep";
    }());
    ASSERT_TRUE(ok) << err;
}

// ---------------------------------------------------------------------------
// Parameters: multiple, NULL, type variety
// ---------------------------------------------------------------------------

/**
 * @brief A prepared statement correctly binds multiple parameters in one execution.
 */
TEST_F(PreparedStatementsIntegration, MultipleParameters) {
    ASSERT_TRUE(db_->prepare("test_prepare_multi", "INSERT INTO test_prepared (value) VALUES ($1 || ' - ' || $2 || ' - ' || $3)",
                             type_oid_sequence{oid::text, oid::text, oid::text}, discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->execute("test_prepare_multi", params{std::string("string"), std::string("42"), std::string("3.14159")}, discard_query,
                             discard_error)
                    .await());

    bool verify_success = false;
    auto status         = db_->execute(
                                 "SELECT value FROM test_prepared ORDER BY id",
                                 [&verify_success](Transaction &, results result) {
                             ASSERT_EQ(result.size(), 1U);
                             EXPECT_EQ(result[0][0].as<std::string>(), "string - 42 - 3.14159");
                             verify_success = true;
                                 },
                                 [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify data: " << e.what(); })
                              .await();
    ASSERT_TRUE(status);
    ASSERT_TRUE(verify_success);
}

/**
 * @brief A prepared statement handles NULL parameters and stores them as SQL NULL.
 */
TEST_F(PreparedStatementsIntegration, NullParameters) {
    // Recreate with a nullable integer column.
    ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_prepared", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE test_prepared (id SERIAL PRIMARY KEY, value TEXT, optional_value INTEGER)", discard_query,
                             discard_error)
                    .await());

    // Literal NULL in the SQL (no $2 bound).
    ASSERT_TRUE(db_->prepare("test_null_param", "INSERT INTO test_prepared (value, optional_value) VALUES ($1, NULL)",
                             type_oid_sequence{oid::text}, discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->execute(
                       "test_null_param", params{std::string("with_null")}, [](Transaction &, results) {},
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed with NULL value: " << e.what(); })
                    .await());

    // Bound non-NULL value.
    ASSERT_TRUE(db_->prepare("test_value_param", "INSERT INTO test_prepared (value, optional_value) VALUES ($1, $2)",
                             type_oid_sequence{oid::text, oid::int4}, discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->execute(
                       "test_value_param", params{std::string("with_value"), 42}, [](Transaction &, results) {},
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed with non-null insert: " << e.what(); })
                    .await());

    // NULL row decodes to is_null().
    bool null_verified = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT value, optional_value FROM test_prepared WHERE value = 'with_null'",
                       [&null_verified](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][0].as<std::string>(), "with_null");
                           EXPECT_TRUE(result[0][1].is_null());
                           null_verified = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify null data: " << e.what(); })
                    .await());
    ASSERT_TRUE(null_verified);

    // Non-NULL row decodes to its value.
    bool value_verified = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT value, optional_value FROM test_prepared WHERE value = 'with_value'",
                       [&value_verified](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][0].as<std::string>(), "with_value");
                           ASSERT_FALSE(result[0][1].is_null());
                           EXPECT_EQ(result[0][1].as<int>(), 42);
                           value_verified = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify non-null data: " << e.what(); })
                    .await());
    ASSERT_TRUE(value_verified);
}

/**
 * @brief A prepared statement binds integer, text and boolean parameters and they decode
 *        back to the exact C++ values.
 */
TEST_F(PreparedStatementsIntegration, VariousDataTypes) {
    ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_types", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE test_types (id SERIAL PRIMARY KEY, int_val INTEGER, text_val TEXT, bool_val BOOLEAN)",
                             discard_query, discard_error)
                    .await());

    ASSERT_TRUE(db_->prepare("test_types_insert", "INSERT INTO test_types (int_val, text_val, bool_val) VALUES ($1, $2, $3)",
                             type_oid_sequence{oid::int4, oid::text, oid::boolean}, discard_prepare, discard_error)
                    .await());

    ASSERT_TRUE(db_->execute(
                       "test_types_insert", params{42, std::string("text value"), true}, [](Transaction &, results) {},
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to insert data: " << e.what(); })
                    .await());

    bool verify_success = false;
    auto status         = db_->execute(
                                 "SELECT int_val, text_val, bool_val FROM test_types LIMIT 1",
                                 [&verify_success](Transaction &, results result) {
                             ASSERT_EQ(result.size(), 1U);
                             EXPECT_EQ(result[0][0].as<int>(), 42);
                             EXPECT_EQ(result[0][1].as<std::string>(), "text value");
                             EXPECT_EQ(result[0][2].as<bool>(), true);
                             verify_success = true;
                                 },
                                 [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify data: " << e.what(); })
                              .await();
    ASSERT_TRUE(status);
    ASSERT_TRUE(verify_success);

    (void) db_->execute("DROP TABLE IF EXISTS test_types", discard_query, discard_error).await();
}

// ---------------------------------------------------------------------------
// Parameter-count behavior — assert the exact PostgreSQL bind-arity SQLSTATE
// ---------------------------------------------------------------------------

/**
 * @brief Binding the wrong number of parameters is a PostgreSQL protocol violation (08P01).
 *
 * The prepared statement requires exactly two parameters. Supplying one (too few) or three
 * (too many) must surface a server-reported error with SQLSTATE `08P01`
 * (`sqlstate::protocol_violation`) — "bind message supplies N parameters, but prepared
 * statement '...' requires M". (Fixes the original test, which only `std::cout`-logged the
 * outcome and asserted nothing.)
 */
TEST_F(PreparedStatementsIntegration, ParameterCountBehavior) {
    ASSERT_TRUE(db_->prepare("two_params", "INSERT INTO test_prepared (value) VALUES ($1 || ' - ' || $2)",
                             type_oid_sequence{oid::text, oid::text}, discard_prepare, discard_error)
                    .await());

    // Correct arity succeeds.
    bool success = false;
    ASSERT_TRUE(db_->execute(
                       "two_params", params{std::string("param1"), std::string("param2")},
                       [&success](Transaction &, results) { success = true; },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed with correct params: " << e.what(); })
                    .await());
    ASSERT_TRUE(success);

    // Too few parameters → 08P01.
    {
        sqlstate::code seen = sqlstate::unknown_code;
        std::string    msg;
        auto           status = db_->execute(
                                       "two_params", params{std::string("only one param")},
                                       [](Transaction &, results) { ADD_FAILURE() << "execute with too few params should not succeed"; },
                                       [&seen, &msg](error::db_error const &e) {
                                 seen = e.sqlstate;
                                 msg  = e.what();
                                       })
                                    .await();
        EXPECT_FALSE(status);
        EXPECT_EQ(seen, sqlstate::protocol_violation) << "too-few-params error: " << msg;
    }

    // Too many parameters → 08P01. The connection must still be usable, so this runs after
    // the previous failure on the same connection.
    {
        sqlstate::code seen = sqlstate::unknown_code;
        std::string    msg;
        auto           status = db_->execute(
                                       "two_params", params{std::string("param1"), std::string("param2"), std::string("extra")},
                                       [](Transaction &, results) { ADD_FAILURE() << "execute with too many params should not succeed"; },
                                       [&seen, &msg](error::db_error const &e) {
                                 seen = e.sqlstate;
                                 msg  = e.what();
                                       })
                                    .await();
        EXPECT_FALSE(status);
        EXPECT_EQ(seen, sqlstate::protocol_violation) << "too-many-params error: " << msg;
    }
}

// ---------------------------------------------------------------------------
// Error paths: nonexistent table at execute, missing / DEALLOCATE'd statement
// ---------------------------------------------------------------------------

/**
 * @brief Preparing against a nonexistent relation may defer validation, but executing it
 *        must fail with `42P01` (undefined_table).
 *
 * Ground-truthed against PostgreSQL 18: the relation is validated during the extended-protocol
 * `Parse` step, so the error is reported at PREPARE time (not deferred to execute) with SQLSTATE
 * `42P01`. The prepare therefore fails and the statement is never stored; we pin the SQLSTATE on
 * the prepare error path. (The previous version assumed deferred validation and asserted on the
 * execute, which only ever saw a client-side "unknown statement" error because the prepare had
 * already failed.)
 */
TEST_F(PreparedStatementsIntegration, PrepareNonexistentTable) {
    sqlstate::code prep_seen = sqlstate::unknown_code;
    std::string    prep_msg;
    auto           prep_status = db_->prepare("prep_nonexistent", "INSERT INTO nonexistent_relation_xyz (value) VALUES ($1)",
                                              type_oid_sequence{oid::text}, discard_prepare,
                                              [&prep_seen, &prep_msg](error::db_error const &e) {
                                        prep_seen = e.sqlstate;
                                        prep_msg  = e.what();
                                              })
                                     .await();
    EXPECT_FALSE(prep_status) << "PREPARE on a nonexistent table must fail at parse time";
    EXPECT_EQ(prep_seen, sqlstate::undefined_table) << "error: " << prep_msg;

    // The failed prepare stored nothing: executing the name is a client-side unknown-statement
    // error (no wire round-trip), distinct from the server-side 42P01 reported above.
    auto exec_status =
        db_->execute(
               "prep_nonexistent", params{std::string("test")},
               [](Transaction &, results) { ADD_FAILURE() << "execute against a never-stored statement must not succeed"; }, discard_error)
            .await();
    EXPECT_FALSE(exec_status);
}

/**
 * @brief Executing a statement name that was never prepared fails (client-side, not hang).
 *
 * The client rejects an unknown name before any wire traffic (`ExecuteQuery::is_valid()`),
 * so this is a client error rather than a server SQLSTATE. We assert the failure is observed
 * via the error callback and the call does not succeed.
 */
TEST_F(PreparedStatementsIntegration, NonExistentPreparedStatement) {
    bool error_detected = false;
    bool chain_error    = false;
    auto status         = db_->execute(
                                 "never_prepared_statement", params{std::string("value")},
                                 [](Transaction &, results) { ADD_FAILURE() << "Should not succeed with non-existent statement"; },
                                 [&error_detected](error::db_error const &) { error_detected = true; })
                              .error([&chain_error](error::db_error const &) { chain_error = true; })
                              .await();
    ASSERT_FALSE(status);
    ASSERT_TRUE(error_detected);
    ASSERT_TRUE(chain_error);

    bool followup_done = false;
    bool followup_ok   = false;
    db_->execute(
        "SELECT 1",
        [&](Transaction &, results r) {
            followup_done = true;
            followup_ok   = r.size() == 1 && r[0][0].as<int>() == 1;
        },
        [&](error::db_error const &) { followup_done = true; });
    const bool completed = qb::pg::test::pump_until([&followup_done] { return followup_done; }, std::chrono::seconds(2));
    if (!completed) {
        db_->disconnect();
        db_.reset(); // do not let fixture teardown enqueue DROP on the stuck connection
    }
    EXPECT_TRUE(completed) << "a local prepared-statement error must leave the connection ready";
    EXPECT_TRUE(followup_ok);
}

TEST_F(PreparedStatementsIntegration, LocalPreparedErrorDisconnectDoesNotSendFollowingQuery) {
    int local_errors = 0;
    db_->execute(
        "never_prepared_statement", params{1}, [](Transaction &, results) { ADD_FAILURE() << "unknown statement succeeded"; },
        [&](error::db_error const &) {
            ++local_errors;
            db_->disconnect();
        });
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return local_errors != 0; }, std::chrono::seconds(2)));
    ASSERT_EQ(local_errors, 1);
    ASSERT_FALSE(db_->is_connection_alive());

    const auto before    = db_->out().size();
    int        successes = 0;
    int        failures  = 0;
    db_->execute("SELECT 1", [&](Transaction &, results) { ++successes; }, [&](error::db_error const &) { ++failures; });
    EXPECT_EQ(db_->out().size(), before) << "a closed connection must not serialize work into its old output buffer";
    EXPECT_EQ(successes, 0);
    EXPECT_EQ(failures, 1);
    db_.reset(); // do not ask this disconnected fixture to execute its teardown DROP
}

/**
 * @brief After SQL DEALLOCATE, execute-by-name fails with `26000` until re-prepared.
 *
 * The name is still cached client-side (so the Bind is sent), but the backend has dropped it
 * → `invalid_sql_statement_name` (26000). The connection must remain usable for a subsequent
 * re-prepare + execute that decodes the new expression's result.
 */
TEST_F(PreparedStatementsIntegration, ExecuteAfterDeallocateFailsThenReprepareWorks) {
    constexpr char const *name = "p_qb_dealloc_session";

    ASSERT_TRUE(db_->prepare(name, "SELECT $1::int", type_oid_sequence{oid::int4}, discard_prepare, discard_error).await());

    bool first_ok = false;
    ASSERT_TRUE(db_->execute(
                       name, params{7},
                       [&first_ok](Transaction &, results r) {
                           ASSERT_EQ(r.size(), 1U);
                           EXPECT_EQ(r[0][0].as<int>(), 7);
                           first_ok = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                    .await());
    ASSERT_TRUE(first_ok);

    ASSERT_TRUE(db_->execute("DEALLOCATE " + std::string(name), discard_query, discard_error).await());

    sqlstate::code seen = sqlstate::unknown_code;
    std::string    msg;
    auto           status = db_->execute(
                                   name, params{1}, [](Transaction &, results) { ADD_FAILURE() << "execute after DEALLOCATE should not succeed"; },
                                   [&seen, &msg](error::db_error const &e) {
                             seen = e.sqlstate;
                             msg  = e.what();
                                   })
                                .await();
    EXPECT_FALSE(status);
    EXPECT_EQ(seen, sqlstate::invalid_sql_statement_name) << "error: " << msg;

    // Re-prepare under the same name with a different expression and confirm it runs.
    ASSERT_TRUE(db_->prepare(name, "SELECT $1::int + 1", type_oid_sequence{oid::int4}, discard_prepare, discard_error).await());
    bool second_ok = false;
    ASSERT_TRUE(db_->execute(
                       name, params{10},
                       [&second_ok](Transaction &, results r) {
                           ASSERT_EQ(r.size(), 1U);
                           EXPECT_EQ(r[0][0].as<int>(), 11);
                           second_ok = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                    .await());
    ASSERT_TRUE(second_ok);
}

// ---------------------------------------------------------------------------
// LRU eviction closes the statement on the server (Huly QB-207)
// ---------------------------------------------------------------------------

namespace prepared_statements_test {

/// The named prepared statements this session holds ON THE SERVER whose name starts with @p prefix,
/// sorted. Read through the simple-query protocol, which neither touches the client cache nor
/// carries a pending Close.
[[nodiscard]] std::vector<std::string>
server_statements(qb::pg::tcp::database &db, std::string const &prefix) {
    std::vector<std::string> names;
    const bool ok = static_cast<bool>(db.execute(
                                            "SELECT name FROM pg_prepared_statements WHERE starts_with(name, '" + prefix + "') ORDER BY name",
                                            [&names](Transaction &, results r) {
                                                for (auto const &row : r)
                                                    names.push_back(row[0].as<std::string>());
                                            },
                                            [](error::db_error const &e) { ADD_FAILURE() << "pg_prepared_statements: " << e.what(); })
                                          .await());
    EXPECT_TRUE(ok);
    return names;
}

/// `execute(name)` answers `expected` (a one-column int result); false on any failure.
[[nodiscard]] bool
executes_to(qb::pg::tcp::database &db, std::string const &name, int expected) {
    int        got = -1;
    const bool ok  = static_cast<bool>(db.execute(
                                             name, params{},
                                             [&got](Transaction &, results r) {
                                                if (r.size() == 1U)
                                                    got = r[0][0].as<int>();
                                             },
                                             discard_error)
                                           .await());
    return ok && got == expected;
}

} // namespace prepared_statements_test

/**
 * @brief The statement the LRU evicts is closed on the server: after N+1 distinct prepares the
 *        backend holds N, and the evicted name can be prepared again.
 *
 * The eviction used to be local only: the backend kept every statement ever prepared on the
 * connection (an unbounded leak in a long-lived session), and re-preparing an evicted name — the
 * one recovery the client's "not registered" error asks for — failed on the server with 42P05
 * (`duplicate_prepared_statement`), because the name was still taken there. 100 is the cache's
 * default capacity (`PreparedStorage::_max_size`, asserted through the public accessor below).
 */
TEST_F(PreparedStatementsIntegration, LruEvictionClosesTheEvictedStatementOnTheServer) {
    using prepared_statements_test::server_statements;
    constexpr int kDefaultCapacity = 100;
    const auto    name             = [](int i) {
        std::string digits = std::to_string(i);
        return "qb207_" + std::string(3 - digits.size(), '0') + digits;
    };

    for (int i = 0; i <= kDefaultCapacity; ++i)
        ASSERT_TRUE(db_->prepare(name(i), "SELECT " + std::to_string(i), type_oid_sequence{}, discard_prepare, discard_error).await())
            << name(i);

    auto held = server_statements(*db_, "qb207_");
    EXPECT_EQ(held.size(), static_cast<std::size_t>(kDefaultCapacity)) << "the server must hold exactly the cached statements";
    ASSERT_FALSE(held.empty());
    EXPECT_EQ(held.front(), name(1)) << "the least recently used statement must be gone from the server";

    // The client refuses the evicted name before any wire traffic ...
    EXPECT_FALSE(prepared_statements_test::executes_to(*db_, name(0), 0));
    // ... and preparing it again works, which pushes the next LRU entry out the same way.
    sqlstate::code seen = sqlstate::unknown_code;
    std::string    msg;
    ASSERT_TRUE(db_->prepare(name(0), "SELECT 1000", type_oid_sequence{}, discard_prepare,
                             [&seen, &msg](error::db_error const &e) {
                                 seen = e.sqlstate;
                                 msg  = e.what();
                             })
                    .await())
        << "re-preparing an evicted statement failed (SQLSTATE " << static_cast<int>(seen) << "): " << msg;
    EXPECT_TRUE(prepared_statements_test::executes_to(*db_, name(0), 1000));

    held = server_statements(*db_, "qb207_");
    EXPECT_EQ(held.size(), static_cast<std::size_t>(kDefaultCapacity));
    EXPECT_TRUE(std::find(held.begin(), held.end(), name(0)) != held.end());
    EXPECT_TRUE(std::find(held.begin(), held.end(), name(1)) == held.end());
}

/**
 * @brief `prepared_cache_capacity()` bounds the statements the server holds: an eviction by a
 *        Parse closes in that Parse's message, a shrink closes in the next Parse or Bind, and the
 *        inline `query(sql, args...)` path evicts a named statement like any other Parse.
 */
TEST_F(PreparedStatementsIntegration, PreparedCacheCapacityBoundsTheServerSideStatements) {
    using prepared_statements_test::executes_to;
    using prepared_statements_test::server_statements;
    using names = std::vector<std::string>;

    EXPECT_EQ(db_->prepared_cache_capacity(), 100u) << "the default the eviction test above relies on";
    db_->prepared_cache_capacity(3);
    EXPECT_EQ(db_->prepared_cache_capacity(), 3u);

    ASSERT_TRUE(db_->prepare("qb207cap_a", "SELECT 1", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("qb207cap_b", "SELECT 2", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("qb207cap_c", "SELECT 3", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(executes_to(*db_, "qb207cap_a", 1)); // a becomes the most recently used; b is the LRU

    ASSERT_TRUE(db_->prepare("qb207cap_d", "SELECT 4", type_oid_sequence{}, discard_prepare, discard_error).await());
    EXPECT_EQ(server_statements(*db_, "qb207cap_"), (names{"qb207cap_a", "qb207cap_c", "qb207cap_d"}));
    EXPECT_FALSE(executes_to(*db_, "qb207cap_b", 2)) << "an evicted name is refused client-side";

    // A shrink evicts at once (c, then a); the Closes it owes ride the next Bind, not a query of
    // their own: the simple-query read in between still sees all three.
    db_->prepared_cache_capacity(1);
    EXPECT_EQ(server_statements(*db_, "qb207cap_").size(), 3U);
    ASSERT_TRUE(executes_to(*db_, "qb207cap_d", 4));
    EXPECT_EQ(server_statements(*db_, "qb207cap_"), (names{"qb207cap_d"}));

    // The inline query parses the unnamed statement into the same one-slot cache: d is evicted and
    // closed in that Parse's message.
    int  inline_value = 0;
    bool inline_ok    = false;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        auto r = co_await db_->query("SELECT $1::int + 1", 41);
        if (r.ok() && r.result().size() == 1U) {
            inline_value = r.result()[0][0].as<int>();
            inline_ok    = true;
        }
    }());
    ASSERT_TRUE(inline_ok);
    EXPECT_EQ(inline_value, 42);
    EXPECT_TRUE(server_statements(*db_, "qb207cap_").empty());
    EXPECT_FALSE(executes_to(*db_, "qb207cap_d", 4));

    db_->prepared_cache_capacity(0); // 0 restores the default
    EXPECT_EQ(db_->prepared_cache_capacity(), 100u);
}

// ---------------------------------------------------------------------------
// A stale cached plan is re-prepared (Huly QB-114)
// ---------------------------------------------------------------------------

namespace prepared_statements_test {

/// What one `execute(name)` returned: its first row's columns as text, or the failure.
struct shape_result {
    bool                     ok = false;
    sqlstate::code           sqlstate{sqlstate::unknown_code};
    std::string              what;
    std::vector<std::string> types; ///< The result columns' type OIDs, as decimal text
    std::vector<std::string> row;   ///< The first row, every column read as text
};

[[nodiscard]] shape_result
execute_shape(qb::pg::tcp::database &db, std::string const &name) {
    shape_result out;
    (void) db
        .execute(
            name, params{},
            [&out](Transaction &, results r) {
                out.ok = true;
                for (auto const &column : r.row_description())
                    out.types.push_back(std::to_string(static_cast<int>(column.type_oid)));
                if (r.size() != 1U)
                    return;
                // Each column read through the type its OWN description names: an int4, an int8,
                // else text -- so a stale description would read the wrong width.
                for (std::size_t c = 0; c < static_cast<std::size_t>(r.columns_size()); ++c) {
                    const auto type = r.row_description()[c].type_oid;
                    if (type == oid::int4)
                        out.row.push_back(std::to_string(r[0][c].as<std::int32_t>()));
                    else if (type == oid::int8)
                        out.row.push_back(std::to_string(r[0][c].as<std::int64_t>()));
                    else
                        out.row.push_back(r[0][c].as<std::string>());
                }
            },
            [&out](error::db_error const &e) {
                out.sqlstate = e.sqlstate;
                out.what     = e.what();
            })
        .await();
    return out;
}

[[nodiscard]] bool
simple(qb::pg::tcp::database &db, std::string const &sql) {
    return static_cast<bool>(db.execute(sql, discard_query, discard_error).await());
}

} // namespace prepared_statements_test

/**
 * @brief A DDL that changes a prepared statement's result columns makes PostgreSQL refuse its next
 *        Bind with 0A000 ("cached plan must not change result type", routine
 *        `RevalidateCachedQuery`). Outside a block the client re-prepares the statement and binds it
 *        again, once, so the caller gets the NEW shape -- and the server holds the statement once.
 *        The re-preparation clears the mark: the next execution is not re-prepared again.
 */
TEST_F(PreparedStatementsIntegration, AStaleCachedPlanIsRePreparedAndTheExecutionRetried) {
    using namespace prepared_statements_test;
    const auto start = db_->stats();
    ASSERT_TRUE(simple(*db_, "CREATE TEMP TABLE qb114_shape (id int)"));
    ASSERT_TRUE(simple(*db_, "INSERT INTO qb114_shape VALUES (7)"));
    ASSERT_TRUE(db_->prepare("qb114_star", "SELECT * FROM qb114_shape", type_oid_sequence{}, discard_prepare, discard_error).await());
    const auto first = execute_shape(*db_, "qb114_star");
    ASSERT_TRUE(first.ok) << first.what;
    EXPECT_EQ(first.row, (std::vector<std::string>{"7"}));

    ASSERT_TRUE(simple(*db_, "ALTER TABLE qb114_shape ADD COLUMN v text DEFAULT 'x'"));
    const auto before = db_->stats();
    const auto again  = execute_shape(*db_, "qb114_star");
    const auto after  = db_->stats();

    ASSERT_TRUE(again.ok) << "SQLSTATE " << static_cast<int>(again.sqlstate) << ": " << again.what;
    EXPECT_EQ(again.row, (std::vector<std::string>{"7", "x"}));
    EXPECT_EQ(after.prepared_replans - before.prepared_replans, 1U);
    EXPECT_EQ(after.errors - before.errors, 0U);
    EXPECT_EQ(server_statements(*db_, "qb114_"), (std::vector<std::string>{"qb114_star"}));

    const auto next = execute_shape(*db_, "qb114_star");
    const auto end  = db_->stats();
    ASSERT_TRUE(next.ok) << "SQLSTATE " << static_cast<int>(next.sqlstate) << ": " << next.what;
    EXPECT_EQ(next.row, (std::vector<std::string>{"7", "x"}));
    EXPECT_EQ(end.prepared_replans - start.prepared_replans, 1U) << "the re-preparation cleared the statement's mark";
    (void) simple(*db_, "DROP TABLE qb114_shape");
}

/**
 * @brief The Bind of the retry takes its result formats from the re-prepared columns: a column
 *        widened from int to bigint is read as the 8-byte binary integer the server now sends.
 */
TEST_F(PreparedStatementsIntegration, AColumnTypeChangeIsReadWithTheNewType) {
    using namespace prepared_statements_test;
    ASSERT_TRUE(simple(*db_, "CREATE TEMP TABLE qb114_type (n int)"));
    ASSERT_TRUE(simple(*db_, "INSERT INTO qb114_type VALUES (7)"));
    ASSERT_TRUE(db_->prepare("qb114_n", "SELECT n FROM qb114_type", type_oid_sequence{}, discard_prepare, discard_error).await());
    const auto first = execute_shape(*db_, "qb114_n");
    ASSERT_TRUE(first.ok) << first.what;
    EXPECT_EQ(first.types, (std::vector<std::string>{std::to_string(static_cast<int>(oid::int4))}));

    ASSERT_TRUE(simple(*db_, "ALTER TABLE qb114_type ALTER COLUMN n TYPE bigint"));
    ASSERT_TRUE(simple(*db_, "UPDATE qb114_type SET n = 5000000000"));
    const auto again = execute_shape(*db_, "qb114_n");

    ASSERT_TRUE(again.ok) << "SQLSTATE " << static_cast<int>(again.sqlstate) << ": " << again.what;
    EXPECT_EQ(again.types, (std::vector<std::string>{std::to_string(static_cast<int>(oid::int8))}));
    EXPECT_EQ(again.row, (std::vector<std::string>{"5000000000"}));
    (void) simple(*db_, "DROP TABLE qb114_type");
}

/**
 * @brief Inside a block the 0A000 is the caller's: the server aborted the block, and a retry would
 *        only fail with 25P02. The statement is marked, so after the ROLLBACK its next execution
 *        re-prepares it before binding.
 */
TEST_F(PreparedStatementsIntegration, InsideABlockTheStalePlanReachesTheCallerThenTheNextExecutionRePrepares) {
    using namespace prepared_statements_test;
    ASSERT_TRUE(simple(*db_, "CREATE TEMP TABLE qb114_block (id int)"));
    ASSERT_TRUE(simple(*db_, "INSERT INTO qb114_block VALUES (3)"));
    ASSERT_TRUE(db_->prepare("qb114_block_star", "SELECT * FROM qb114_block", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(execute_shape(*db_, "qb114_block_star").ok);
    ASSERT_TRUE(simple(*db_, "ALTER TABLE qb114_block ADD COLUMN v text DEFAULT 'b'"));

    const auto before = db_->stats();
    ASSERT_TRUE(simple(*db_, "BEGIN"));
    const auto in_block = execute_shape(*db_, "qb114_block_star");
    ASSERT_TRUE(simple(*db_, "ROLLBACK"));
    const auto after_rollback = execute_shape(*db_, "qb114_block_star");
    const auto after          = db_->stats();

    EXPECT_FALSE(in_block.ok);
    EXPECT_EQ(in_block.sqlstate, sqlstate::feature_not_supported) << in_block.what;
    ASSERT_TRUE(after_rollback.ok) << "SQLSTATE " << static_cast<int>(after_rollback.sqlstate) << ": " << after_rollback.what;
    EXPECT_EQ(after_rollback.row, (std::vector<std::string>{"3", "b"}));
    EXPECT_EQ(after.prepared_replans - before.prepared_replans, 1U);
    (void) simple(*db_, "DROP TABLE qb114_block");
}

/**
 * @brief A 0A000 from `RevalidateCachedQuery` that the EXECUTION raises is not the statement's: here
 *        a function EXECUTEs a SQL-level prepared statement whose table changed. The server sent
 *        BindComplete -- the statement's own plan was valid -- so the error is the caller's: nothing
 *        is replayed (the function's nextval() ran once, a replay would run it again: a sequence is not
 *        rolled back), nothing is re-prepared, and the statement is not marked.
 */
TEST_F(PreparedStatementsIntegration, AStalePlanRaisedByTheExecutionReachesTheCallerAndIsNotReplayed) {
    using namespace prepared_statements_test;
    ASSERT_TRUE(simple(*db_, "CREATE TEMP SEQUENCE qb114_calls"));
    ASSERT_TRUE(simple(*db_, "CREATE TEMP TABLE qb114_inner (id int)"));
    ASSERT_TRUE(simple(*db_, "INSERT INTO qb114_inner VALUES (1)"));
    ASSERT_TRUE(simple(*db_, "PREPARE qb114_inner_sql AS SELECT * FROM qb114_inner"));
    ASSERT_TRUE(simple(*db_, "CREATE FUNCTION pg_temp.qb114_run() RETURNS bigint LANGUAGE plpgsql AS $$ DECLARE n bigint; "
                             "BEGIN n := nextval('qb114_calls'); EXECUTE 'EXECUTE qb114_inner_sql'; RETURN n; END $$"));
    ASSERT_TRUE(db_->prepare("qb114_outer", "SELECT pg_temp.qb114_run()", type_oid_sequence{}, discard_prepare, discard_error).await());
    const auto first = execute_shape(*db_, "qb114_outer");
    ASSERT_TRUE(first.ok) << first.what;
    EXPECT_EQ(first.row, (std::vector<std::string>{"1"}));

    ASSERT_TRUE(simple(*db_, "ALTER TABLE qb114_inner ADD COLUMN v text"));
    const auto before = db_->stats();
    const auto failed = execute_shape(*db_, "qb114_outer");
    const auto after  = db_->stats();
    EXPECT_FALSE(failed.ok);
    EXPECT_EQ(failed.sqlstate, sqlstate::feature_not_supported) << failed.what;
    EXPECT_EQ(after.prepared_replans - before.prepared_replans, 0U) << "the execution's error re-prepared the statement";

    // The inner statement prepared again: the next execution is the statement's as it is.
    ASSERT_TRUE(simple(*db_, "DEALLOCATE qb114_inner_sql"));
    ASSERT_TRUE(simple(*db_, "PREPARE qb114_inner_sql AS SELECT * FROM qb114_inner"));
    const auto next = execute_shape(*db_, "qb114_outer");
    const auto end  = db_->stats();
    ASSERT_TRUE(next.ok) << "SQLSTATE " << static_cast<int>(next.sqlstate) << ": " << next.what;
    EXPECT_EQ(next.row, (std::vector<std::string>{"3"})) << "the failed execution ran once: a replay would make it 4";
    EXPECT_EQ(end.prepared_replans - before.prepared_replans, 0U) << "the statement was not marked";
    (void) simple(*db_, "DEALLOCATE qb114_inner_sql");
    (void) simple(*db_, "DROP FUNCTION pg_temp.qb114_run()");
    (void) simple(*db_, "DROP TABLE qb114_inner");
    (void) simple(*db_, "DROP SEQUENCE qb114_calls");
}

// ---------------------------------------------------------------------------
// Statement reuse, prepared SELECT, batch, large result set
// ---------------------------------------------------------------------------

/**
 * @brief Two distinct prepared-statement names coexist and each inserts its own row.
 */
TEST_F(PreparedStatementsIntegration, StatementNameReuse) {
    ASSERT_TRUE(db_->execute("DELETE FROM test_prepared", discard_query, discard_error).await());

    ASSERT_TRUE(db_->prepare("test_stmt_reuse", "INSERT INTO test_prepared (value) VALUES ('first')", type_oid_sequence{}, discard_prepare,
                             discard_error)
                    .await());
    ASSERT_TRUE(db_->execute(
                       "test_stmt_reuse", params{}, [](Transaction &, results) {},
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute first: " << e.what(); })
                    .await());

    ASSERT_TRUE(db_->prepare("test_stmt_reuse_second", "INSERT INTO test_prepared (value) VALUES ('second')", type_oid_sequence{},
                             discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->execute(
                       "test_stmt_reuse_second", params{}, [](Transaction &, results) {},
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute second: " << e.what(); })
                    .await());

    bool verified = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT value FROM test_prepared WHERE value IN ('first', 'second') ORDER BY value",
                       [&verified](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 2U);
                           EXPECT_EQ(result[0][0].as<std::string>(), "first");
                           EXPECT_EQ(result[1][0].as<std::string>(), "second");
                           verified = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify data: " << e.what(); })
                    .await());
    ASSERT_TRUE(verified);
}

/**
 * @brief A prepared SELECT with a LIKE parameter returns the matching rows, and a
 *        non-matching parameter returns an empty result set.
 */
TEST_F(PreparedStatementsIntegration, PreparedSelect) {
    ASSERT_TRUE(db_->execute("INSERT INTO test_prepared (value) VALUES ('select_test_1')", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("INSERT INTO test_prepared (value) VALUES ('select_test_2')", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("INSERT INTO test_prepared (value) VALUES ('other_value')", discard_query, discard_error).await());

    ASSERT_TRUE(db_->prepare("test_select", "SELECT id, value FROM test_prepared WHERE value LIKE $1 ORDER BY id", type_oid_sequence{oid::text},
                             discard_prepare, discard_error)
                    .await());

    bool select_success = false;
    ASSERT_TRUE(db_->execute(
                       "test_select", params{std::string("select\\_test\\_%")},
                       [&select_success](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 2U);
                           EXPECT_FALSE(result[0][0].is_null());
                           EXPECT_EQ(result[0][1].as<std::string>(), "select_test_1");
                           EXPECT_FALSE(result[1][0].is_null());
                           EXPECT_EQ(result[1][1].as<std::string>(), "select_test_2");
                           select_success = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute select: " << e.what(); })
                    .await());
    ASSERT_TRUE(select_success);

    bool empty_success = false;
    ASSERT_TRUE(db_->execute(
                       "test_select", params{std::string("nonexistent\\_%")},
                       [&empty_success](Transaction &, results result) {
                           EXPECT_EQ(result.size(), 0U);
                           empty_success = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute empty select: " << e.what(); })
                    .await());
    ASSERT_TRUE(empty_success);
}

/**
 * @brief Multiple statements can be prepared and executed back to back; all rows land.
 */
TEST_F(PreparedStatementsIntegration, BatchPrepareAndExecute) {
    ASSERT_TRUE(db_->prepare("batch_insert_1", "INSERT INTO test_prepared (value) VALUES ('batch_1')", type_oid_sequence{}, discard_prepare,
                             discard_error)
                    .await());
    ASSERT_TRUE(db_->prepare("batch_insert_2", "INSERT INTO test_prepared (value) VALUES ('batch_2')", type_oid_sequence{}, discard_prepare,
                             discard_error)
                    .await());
    ASSERT_TRUE(db_->prepare("batch_insert_3", "INSERT INTO test_prepared (value) VALUES ('batch_3')", type_oid_sequence{}, discard_prepare,
                             discard_error)
                    .await());

    ASSERT_TRUE(db_->execute("batch_insert_1", params{}, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("batch_insert_2", params{}, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("batch_insert_3", params{}, discard_query, discard_error).await());

    bool verified = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT COUNT(*) FROM test_prepared WHERE value IN ('batch_1', 'batch_2', 'batch_3')",
                       [&verified](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][0].as<int>(), 3);
                           verified = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify batch data: " << e.what(); })
                    .await());
    ASSERT_TRUE(verified);
}

/**
 * @brief A prepared SELECT returns a large result set with correct ordering and content.
 */
TEST_F(PreparedStatementsIntegration, LargeResultSet) {
    ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_large_results", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE test_large_results (id SERIAL PRIMARY KEY, value TEXT)", discard_query, discard_error).await());

    constexpr int num_rows = 100;
    for (int i = 0; i < num_rows; i += 10) {
        std::string batch = "INSERT INTO test_large_results (value) VALUES ";
        for (int j = 0; j < 10; ++j) {
            if (j > 0)
                batch += ", ";
            batch += "('large_row_" + std::to_string(i + j) + "')";
        }
        ASSERT_TRUE(db_->execute(batch, discard_query, discard_error).await());
    }

    ASSERT_TRUE(db_->prepare("select_large", "SELECT id, value FROM test_large_results ORDER BY id", type_oid_sequence{}, discard_prepare,
                             discard_error)
                    .await());

    bool large_success = false;
    ASSERT_TRUE(db_->execute(
                       "select_large", params{},
                       [&large_success](Transaction &, results result) {
                           ASSERT_EQ(result.size(), static_cast<std::size_t>(num_rows));
                           EXPECT_EQ(result[0][1].as<std::string>(), "large_row_0");
                           EXPECT_EQ(result[num_rows / 2][1].as<std::string>(), "large_row_" + std::to_string(num_rows / 2));
                           EXPECT_EQ(result[num_rows - 1][1].as<std::string>(), "large_row_" + std::to_string(num_rows - 1));
                           large_success = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute large select: " << e.what(); })
                    .await());
    ASSERT_TRUE(large_success);

    (void) db_->execute("DROP TABLE IF EXISTS test_large_results", discard_query, discard_error).await();
}

// ---------------------------------------------------------------------------
// Transaction visibility (SQL-level BEGIN/COMMIT/ROLLBACK around prepared inserts)
// ---------------------------------------------------------------------------

/**
 * @brief Prepared inserts inside an explicit SQL transaction respect COMMIT and ROLLBACK.
 */
TEST_F(PreparedStatementsIntegration, SqlTransactionBehavior) {
    ASSERT_TRUE(db_->execute("DELETE FROM test_prepared", discard_query, discard_error).await());

    // COMMIT path.
    ASSERT_TRUE(db_->execute("BEGIN", discard_query, discard_error).await());
    ASSERT_TRUE(
        db_->prepare("tx_insert", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text}, discard_prepare, discard_error)
            .await());
    ASSERT_TRUE(db_->execute("tx_insert", params{std::string("sql_transaction_test")}, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("COMMIT", discard_query, discard_error).await());

    bool committed_visible = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT value FROM test_prepared WHERE value = 'sql_transaction_test'",
                       [&committed_visible](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][0].as<std::string>(), "sql_transaction_test");
                           committed_visible = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify committed data: " << e.what(); })
                    .await());
    ASSERT_TRUE(committed_visible);

    // ROLLBACK path.
    ASSERT_TRUE(db_->execute("BEGIN", discard_query, discard_error).await());
    ASSERT_TRUE(db_->prepare("tx_rollback_insert", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text},
                             discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->execute("tx_rollback_insert", params{std::string("should_be_rolled_back")}, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("ROLLBACK", discard_query, discard_error).await());

    bool rollback_verified = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT value FROM test_prepared WHERE value = 'should_be_rolled_back'",
                       [&rollback_verified](Transaction &, results result) {
                           EXPECT_EQ(result.size(), 0U);
                           rollback_verified = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to verify rolled back data: " << e.what(); })
                    .await());
    ASSERT_TRUE(rollback_verified);
}

// ---------------------------------------------------------------------------
// Parameter edge cases — fail loudly on a failed verify (no silent continue)
// ---------------------------------------------------------------------------

/**
 * @brief Prepared parameters survive a battery of edge-case text values intact.
 *
 * Covers empty strings, special/SQL-injection characters, long strings, and unicode. Every
 * round-trip must succeed AND decode back to the exact inserted value. A failed verify query
 * raises `ADD_FAILURE()` (the original swallowed it via `verify_success=false; continue;`).
 */
TEST_F(PreparedStatementsIntegration, ParameterTypeEdgeCases) {
    ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_param_types", discard_query, discard_error).await());
    ASSERT_TRUE(
        db_->execute("CREATE TEMP TABLE test_param_types (id SERIAL PRIMARY KEY, int_val INTEGER, text_val TEXT)", discard_query, discard_error)
            .await());

    ASSERT_TRUE(db_->prepare("insert_types", "INSERT INTO test_param_types (int_val, text_val) VALUES ($1, $2)",
                             type_oid_sequence{oid::int4, oid::text}, discard_prepare, discard_error)
                    .await());
    // Named execute() takes a prepared-statement name, so the verify query is prepared too.
    ASSERT_TRUE(db_->prepare("verify_by_int", "SELECT text_val FROM test_param_types WHERE int_val = $1", type_oid_sequence{oid::int4},
                             discard_prepare, discard_error)
                    .await());

    const std::vector<std::pair<int, std::string>> test_cases = {
        {-1000000, "Large negative value"},
        {1000000, "Large positive value"},
        {42, ""},                                                                       // empty string
        {43, "Special chars: !@#$%^&*(){}[]<>?/\\|'\"`~"},                              // special characters
        {44, std::string(1000, 'x')},                                                   // long string
        {45, "Unicode: \xC3\xA1\xC3\xA9\xC3\xAD\xC3\xB3\xC3\xBA\xC3\xB1 \xE2\x82\xAC"}, // unicode (UTF-8)
        {46, "'; DROP TABLE students; --"}                                              // SQL-injection attempt (must be inert)
    };

    for (const auto &test_case : test_cases) {
        ASSERT_TRUE(db_->execute(
                           "insert_types", params{test_case.first, test_case.second}, [](Transaction &, results) {},
                           [&test_case](error::db_error const &e) {
                               ADD_FAILURE() << "Failed to insert test case " << test_case.first << ": " << e.what();
                           })
                        .await())
            << "insert status false for test case " << test_case.first;
    }

    for (const auto &test_case : test_cases) {
        bool verify_success = false;
        auto verify_status  = db_->execute(
                                     "verify_by_int", params{test_case.first},
                                     [&verify_success, &test_case](Transaction &, results result) {
                                        ASSERT_EQ(result.size(), 1U);
                                        EXPECT_EQ(result[0][0].as<std::string>(), test_case.second);
                                        verify_success = true;
                                     },
                                     [&test_case](error::db_error const &e) {
                                        ADD_FAILURE() << "Failed to verify test case " << test_case.first << ": " << e.what();
                                     })
                                  .await();
        EXPECT_TRUE(verify_status) << "verify query status false for test case " << test_case.first;
        EXPECT_TRUE(verify_success) << "verify did not run for test case " << test_case.first;
    }

    (void) db_->execute("DROP TABLE IF EXISTS test_param_types", discard_query, discard_error).await();
}

// ---------------------------------------------------------------------------
// prepare_file — from a writable temp dir
// ---------------------------------------------------------------------------

/**
 * @brief prepare_file loads SQL from a file and the prepared statement executes correctly.
 *
 * Exercises all three prepare_file overloads (callback pair, success-only, discard) plus the
 * throwing non-existent-file path. SQL files are created under
 * `std::filesystem::temp_directory_path()` and removed afterward.
 */
TEST_F(PreparedStatementsIntegration, PrepareFromFile) {
    const std::filesystem::path temp_file  = std::filesystem::temp_directory_path() / "qbm_pgsql_test_query.sql";
    const std::filesystem::path temp_file2 = std::filesystem::temp_directory_path() / "qbm_pgsql_test_query2.sql";
    const std::filesystem::path temp_file3 = std::filesystem::temp_directory_path() / "qbm_pgsql_test_query3.sql";

    ASSERT_TRUE(db_->execute("DELETE FROM test_prepared", discard_query, discard_error).await());

    // 1) Callback pair overload — INSERT ... RETURNING.
    {
        std::ofstream sql_file(temp_file);
        ASSERT_TRUE(sql_file.is_open());
        sql_file << "-- This is a test SQL file for prepare_file\n"
                 << "INSERT INTO test_prepared (value) VALUES ($1)\n"
                 << "RETURNING id, value";
    }
    ASSERT_TRUE(std::filesystem::exists(temp_file));

    bool prepare_success = false;
    ASSERT_TRUE(db_->prepare_file(
                       "file_prepared_stmt", temp_file, {oid::text},
                       [&prepare_success](Transaction &, PreparedQuery const &query) {
                           EXPECT_EQ(query.name, "file_prepared_stmt");
                           EXPECT_NE(query.expression.find("INSERT INTO test_prepared"), std::string::npos);
                           prepare_success = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to prepare from file: " << e.what(); })
                    .await());
    ASSERT_TRUE(prepare_success);

    bool execute_success = false;
    ASSERT_TRUE(db_->execute(
                       "file_prepared_stmt", params{std::string("from_file_test")},
                       [&execute_success](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][1].as<std::string>(), "from_file_test");
                           execute_success = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute file-prepared statement: " << e.what(); })
                    .await());
    ASSERT_TRUE(execute_success);

    // 2) Success-only overload.
    {
        std::ofstream sql_file(temp_file2);
        ASSERT_TRUE(sql_file.is_open());
        sql_file << "SELECT value FROM test_prepared WHERE value = $1";
    }
    bool prepare2_success = false;
    ASSERT_TRUE(db_->prepare_file("file_select_stmt", temp_file2, {oid::text},
                                  [&prepare2_success](Transaction &, PreparedQuery const &) { prepare2_success = true; })
                    .await());
    ASSERT_TRUE(prepare2_success);

    bool select_via_file = false;
    ASSERT_TRUE(db_->execute(
                       "file_select_stmt", params{std::string("from_file_test")},
                       [&select_via_file](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][0].as<std::string>(), "from_file_test");
                           select_via_file = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute file_select_stmt: " << e.what(); })
                    .await());
    ASSERT_TRUE(select_via_file);

    // 3) Discard overload (fire-and-forget prepare + callback execute).
    {
        std::ofstream sql_file(temp_file3);
        ASSERT_TRUE(sql_file.is_open());
        sql_file << "SELECT COUNT(*) FROM test_prepared";
    }
    ASSERT_TRUE(db_->prepare_file("file_count_stmt", temp_file3, type_oid_sequence{}, discard_prepare, discard_error).await());

    bool count_success = false;
    ASSERT_TRUE(db_->execute(
                       "file_count_stmt", params{},
                       [&count_success](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_GT(result[0][0].as<int>(), 0); // at least the row we inserted
                           count_success = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to execute file_count_stmt: " << e.what(); })
                    .await());
    ASSERT_TRUE(count_success);

    // 4) Non-existent file: prepare_file throws (and fires the error callback first).
    bool error_caught = false;
    try {
        db_->prepare_file(
            "nonexistent_file", std::filesystem::temp_directory_path() / "qbm_pgsql_nonexistent.sql", {oid::text},
            [](Transaction &, PreparedQuery const &) { ADD_FAILURE() << "Should not succeed with non-existent file"; },
            [&error_caught](error::db_error const &) { error_caught = true; });
        ADD_FAILURE() << "prepare_file should have thrown for a non-existent file";
    } catch (const error::db_error &) {
        // Expected.
    }
    EXPECT_TRUE(error_caught) << "Error callback should have fired before the exception was thrown";

    std::filesystem::remove(temp_file);
    std::filesystem::remove(temp_file2);
    std::filesystem::remove(temp_file3);
}

// ---------------------------------------------------------------------------
// Batched prepared execute inside one transaction (correctness only — no timing).
// Preserves the unique async-batch coverage from the retired AsyncPerformanceComparison;
// the prepared-vs-adhoc timing comparison lives in benchmark/wire/prepared-throughput-bench.cpp.
// ---------------------------------------------------------------------------

/**
 * @brief Many prepared inserts queued inside a single `begin` transaction all land.
 *
 * Queues `kBatch` prepared executes against one transaction, awaits once, and asserts the
 * exact committed row count — exercising the batched Bind/Execute pipeline without any
 * wall-clock assertion.
 */
TEST_F(PreparedStatementsIntegration, AsyncBatchedPreparedInsertsAllLand) {
    static constexpr int kBatch = 100;

    ASSERT_TRUE(db_->execute("DELETE FROM test_prepared", discard_query, discard_error).await());
    ASSERT_TRUE(db_->prepare("async_batch_insert", "INSERT INTO test_prepared (value) VALUES ($1)", type_oid_sequence{oid::text},
                             discard_prepare, discard_error)
                    .await());

    bool queued = false;
    auto status = db_->begin(
                         [&queued](Transaction &tr) {
                             for (int i = 0; i < kBatch; ++i) {
                                 tr.execute(
                                     "async_batch_insert", params{std::string("prepared_") + std::to_string(i)}, [](Transaction &, results) {},
                                     [i](error::db_error const &e) { ADD_FAILURE() << "Failed at " << i << ": " << e.what(); });
                             }
                             queued = true;
                         },
                         [](error::db_error const &e) { ADD_FAILURE() << "Transaction failed: " << e.what(); })
                      .await();
    ASSERT_TRUE(status);
    ASSERT_TRUE(queued);

    bool counted = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT COUNT(*) FROM test_prepared",
                       [&counted](Transaction &, results result) {
                           ASSERT_EQ(result.size(), 1U);
                           EXPECT_EQ(result[0][0].as<int>(), kBatch);
                           counted = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << "Failed to count rows: " << e.what(); })
                    .await());
    ASSERT_TRUE(counted);
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
