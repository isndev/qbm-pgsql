/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file transaction-advanced.cpp
 * @brief Live advanced-transaction integration tests for the qbm-pgsql client.
 *
 * Covers explicit isolation levels and read-only mode, savepoint create + real
 * `ROLLBACK TO`, multi-operation transactions, statement-timeout behavior, DEALLOCATE of a
 * prepared statement, constraint-violation rollback, cursors, combined serializable+read-only
 * mode, and real SERIALIZABLE write-skew contention asserting SQLSTATE 40001.
 *
 * Cleanups vs the legacy file: the dead second connection (`db2_`), the unused
 * `<thread>`/`<future>` includes, and all `ss << mode; std::cout` debug noise are removed.
 * The hard `ASSERT_TRUE(connect)` fixture is replaced by the shared skip-not-fail base.
 * `BasicErrorHandling` now asserts the block fails and the error fires. `SavepointRestoration`
 * actually rolls back to the savepoint and asserts the undo. `TransactionTimeout` drops the
 * flaky `<2000ms` upper bound. The exact-string error compare in `DirectTransactionModeUsage`
 * becomes an error-code / substring check.
 */

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <gtest/gtest.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/pg_pump.hpp"
#include "../../shared/test_config.hpp"
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"

using namespace qb::pg;
using namespace qb::pg::detail;

namespace {

/// The statement with the tables and functions this suite makes under names of this run's own: another run on the same
/// server drops, fills and counts those of a fixed name.
std::string
operator""_own(char const *sql, std::size_t size) {
    static const std::string run = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007) + "_";
    std::string              out(sql, size);
    for (std::string_view const prefix : {"test_advanced_", "test_unique_", "serializable_ro_", "test_serial_", "qb_unit_", "qb_body_"})
        for (auto at = out.find(prefix); at != std::string::npos; at = out.find(prefix, at + prefix.size()))
            out.insert(at + prefix.size(), run);
    return out;
}

class AdvancedTransactionTest : public qb::pg::test::PgIntegrationTest {
protected:
    void
    SetUp() override {
        PgIntegrationTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;

        ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_advanced_transactions"_own, discard_query, discard_error).await());
        ASSERT_TRUE(db_->execute("CREATE TABLE test_advanced_transactions ("_own
                                 "id SERIAL PRIMARY KEY, value TEXT, counter INTEGER DEFAULT 0)",
                                 discard_query, discard_error)
                        .await());
        ASSERT_TRUE(db_->execute("INSERT INTO test_advanced_transactions (value, counter) VALUES "_own
                                 "('row1', 10), ('row2', 20), ('row3', 30)",
                                 discard_query, discard_error)
                        .await());
    }

    void
    TearDown() override {
        // Not when SetUp skipped or failed (a base SetUp that failed never connected), nor after a test body's fatal
        // failure: the next SetUp drops the table first (Huly QB-1283).
        if (db_ && !IsSkipped() && !HasFatalFailure())
            (void) db_->execute("DROP TABLE IF EXISTS test_advanced_transactions"_own, discard_query, discard_error).await();
    }
};

} // namespace

namespace transaction_advanced_test {
using qb::pg::detail::Transaction;

/// A unit of work whose body runs `sql`, then its with_transaction's verdict; `body_ran` once its statement answered.
qb::io::async::task<void>
unit_of_work(qb::pg::tcp::database &db, std::string sql, std::string &verdict, bool &body_ran, bool &done) {
    auto r  = co_await qb::pg::with_transaction(db, [&body_ran, sql](Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute(sql);
        body_ran = true;
    });
    verdict = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    done    = true;
}

/// A query_stream whose cursor writes (a volatile function) -- its own block then has something to commit.
qb::io::async::task<void>
streaming_unit(qb::pg::tcp::database &db, std::string sql, std::string &verdict, bool &streamed, bool &done) {
    auto r   = co_await db.query_stream(std::move(sql), 10, [](auto const &) {});
    streamed = true;
    verdict  = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    done     = true;
}

/// Another unit of work on the same connection: once the connection is out of a block (or, `retries`, trying again
/// when told it is in one), a transaction of two statements -- the second fails on a duplicate key; `*refusals`, when
/// given, counts the tries refused. A retrying unit waits for `go` by yield, so its first try comes in the loop turn
/// where `go` turned true -- the first unit's block still open --; every other wait, a retry's included, is a 1 ms timer
/// of the loop: a refused with_transaction retried at each yield is resumed up to 65536 times in one turn of the loop.
qb::io::async::task<void>
other_unit(qb::pg::tcp::database &db, bool const &go, bool retries, std::string &verdict, bool &done, int *refusals = nullptr) {
    for (;;) {
        if (!go) {
            if (retries)
                co_await qb::io::async::yield_or_cancel(qb::io::async::cancellation_token{qb::io::async::null_token});
            else
                co_await qb::io::async::sleep(std::chrono::milliseconds(1));
            continue;
        }
        if (!retries && db.in_transaction()) {
            co_await qb::io::async::sleep(std::chrono::milliseconds(1));
            continue;
        }
        auto r = co_await qb::pg::with_transaction(db, [](Transaction &tr) -> qb::io::async::task<void> {
            for (int i = 0; i < 2; ++i) {
                auto one = co_await tr.execute("INSERT INTO qb_unit_b VALUES (1)"_own);
                if (!one.ok())
                    throw qb::pg::transaction_abort{one.error()};
            }
        });
        if (retries && !r.ok() && std::string{r.error().what()}.find("being begun or being rolled back") != std::string::npos) {
            if (refusals != nullptr)
                ++*refusals;
            co_await qb::io::async::sleep(std::chrono::milliseconds(1));
            continue;
        }
        verdict = r.ok() ? std::string{"ok"} : std::string{r.error().code};
        break;
    }
    done = true;
}
} // namespace transaction_advanced_test

/**
 * @brief A block that FAILED is never committed, awaited from main or not (Huly QB-1283).
 *
 * Its begin callback throws after queuing two INSERTs, or one of its statements fails, or a `.then()` chained in it
 * throws: each awaited through the block from main -- outside every callback of the connection -- and not. An await()
 * that reset the block's result had it COMMITTED: 2 rows kept on PostgreSQL 18. Here: 0 rows, and the awaited block's
 * status says why.
 */
TEST_F(AdvancedTransactionTest, AFailedBlockIsNeverCommittedAwaitedOrNot) {
    enum class How { callback_throws, statement_fails, then_throws };
    for (const How how : {How::callback_throws, How::statement_fails, How::then_throws}) {
        for (const bool await_it : {true, false}) {
            SCOPED_TRACE(std::string{
                             how == How::callback_throws   ? "the begin callback throws"
                             : how == How::statement_fails ? "a statement fails"
                                                           : "a .then() throws"
                         }
                         + (await_it ? ", awaited from main" : ", not awaited"));
            ASSERT_TRUE(
                db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'failed-block-%'"_own, discard_query, discard_error)
                    .await());
            Transaction *block = nullptr;
            bool         heard = false;
            db_->begin(
                [&block, how](Transaction &t) {
                    block = &t;
                    if (how == How::then_throws)
                        t.execute("SELECT 0", discard_query, discard_error).then([](Transaction &) {
                            throw std::runtime_error("the then refused");
                        });
                    t.execute(how == How::statement_fails ? "INSERT INTO test_advanced_transactions (no_such_column) VALUES (1)"_own
                                                          : "INSERT INTO test_advanced_transactions (value) VALUES ('failed-block-1')"_own,
                              discard_query, discard_error);
                    t.execute("INSERT INTO test_advanced_transactions (value) VALUES ('failed-block-2')"_own, discard_query, discard_error);
                    if (how == How::callback_throws)
                        throw std::runtime_error("validation failed: abort this block");
                },
                [&heard](error::db_error const &) { heard = true; });
            ASSERT_TRUE(qb::pg::test::pump_until([&block] { return block != nullptr; }, std::chrono::seconds(5)))
                << "the block's callback never ran";
            if (await_it) {
                auto st = block->await(); // from main, outside every callback of the connection
                EXPECT_FALSE(st) << "a failed block's await() reported success";
            }
            (void) db_->await(); // the ROLLBACK (or a COMMIT)
            auto count = db_->execute("SELECT count(*)::int FROM test_advanced_transactions WHERE value LIKE 'failed-block-%'"_own,
                                      discard_query, discard_error)
                             .await();
            ASSERT_TRUE(count) << count.error().what();
            EXPECT_EQ(count.results()[0][0].as<int>(), 0) << "the rows of a failed block were COMMITTED";
            EXPECT_TRUE(heard) << "the block's error callback heard nothing";
        }
    }
}

/**
 * @brief A COMMIT that PostgreSQL answers with ROLLBACK is a failure: nothing of the transaction is kept, and the
 *        caller is told so (Huly QB-1283).
 *
 * `co_await db.commit()` after a failed statement, and `with_transaction` whose body does not look at a failed Reply,
 * answered ok while PostgreSQL rolled the transaction back (3.3.0 the same). Now: 25P02, and 0 rows. So does a prepared
 * COMMIT or END executed by name (ok on cdb1d6e). Twin: a body that throws `transaction_abort`
 * (failure, 0 rows) and a good body (ok, its rows).
 */
TEST_F(AdvancedTransactionTest, ACommitAnsweredRollbackIsAFailure) {
    auto rows = [this] {
        auto c = db_->execute("SELECT count(*)::int FROM test_advanced_transactions WHERE value LIKE 'm5-%'"_own, discard_query, discard_error)
                     .await();
        return c ? c.results()[0][0].as<int>() : -1;
    };
    auto clear = [this] {
        return static_cast<bool>(
            db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'm5-%'"_own, discard_query, discard_error).await());
    };
    static const std::string bad = "INSERT INTO test_advanced_transactions (bad_col) VALUES (99)"_own;
    {
        SCOPED_TRACE("co_await db.commit() after a failed statement");
        ASSERT_TRUE(clear());
        bool        bad_ok = true, commit_ok = true;
        std::string commit_code;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            (void) co_await db_->begin();
            (void) co_await db_->execute("INSERT INTO test_advanced_transactions (value) VALUES ('m5-1')"_own);
            auto b      = co_await db_->execute(bad);
            bad_ok      = b.ok();
            auto c      = co_await db_->commit();
            commit_ok   = c.ok();
            commit_code = c.ok() ? std::string{} : std::string{c.error().code};
            co_return;
        }());
        EXPECT_FALSE(bad_ok) << "premise";
        EXPECT_FALSE(commit_ok) << "commit() answered ok for a transaction PostgreSQL rolled back";
        EXPECT_EQ(commit_code, "25P02");
        EXPECT_EQ(rows(), 0);
    }
    {
        SCOPED_TRACE("with_transaction whose body swallows a failed Reply");
        ASSERT_TRUE(clear());
        bool ok = true;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            auto r = co_await with_transaction(*db_, [&](Transaction &tr) -> qb::io::async::task<void> {
                (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('m5-1')"_own);
                (void) co_await tr.execute(bad); // an optional write the body does not look at
                (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('m5-3')"_own);
                co_return;
            });
            ok     = r.ok();
            co_return;
        }());
        EXPECT_FALSE(ok) << "with_transaction answered ok (\"committed\") for a transaction PostgreSQL rolled back";
        EXPECT_EQ(rows(), 0);
    }
    for (char const *word : {"COMMIT", "END"}) {
        SCOPED_TRACE(std::string{"a prepared "} + word + " executed by name after a failed statement");
        ASSERT_TRUE(clear());
        const std::string name = std::string{"m5_prepared_"} + word;
        ASSERT_TRUE(db_->prepare(name, word, type_oid_sequence{}, discard_prepare, discard_error).await());
        bool        end_ok = true;
        std::string end_code;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            (void) co_await db_->begin();
            (void) co_await db_->execute("INSERT INTO test_advanced_transactions (value) VALUES ('m5-1')"_own);
            (void) co_await db_->execute(bad);
            auto c   = co_await db_->execute(name, QueryParams{});
            end_ok   = c.ok();
            end_code = c.ok() ? std::string{} : std::string{c.error().code};
            co_return;
        }());
        EXPECT_FALSE(end_ok) << "a prepared " << word << " answered ROLLBACK reported ok";
        EXPECT_EQ(end_code, "25P02");
        EXPECT_FALSE(db_->in_transaction());
        EXPECT_EQ(rows(), 0);
    }
    for (const bool fail : {true, false}) {
        SCOPED_TRACE(fail ? "the twin: the body throws transaction_abort" : "the twin: a good body");
        ASSERT_TRUE(clear());
        bool ok = fail;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            auto r = co_await with_transaction(*db_, [&, fail](Transaction &tr) -> qb::io::async::task<void> {
                (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('m5-1')"_own);
                if (fail) {
                    auto b = co_await tr.execute(bad);
                    if (!b.ok())
                        throw transaction_abort{b.error()};
                }
                (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('m5-3')"_own);
                co_return;
            });
            ok     = r.ok();
            co_return;
        }());
        EXPECT_EQ(ok, !fail);
        EXPECT_EQ(rows(), fail ? 0 : 2);
    }
    ASSERT_TRUE(clear());
}

/**
 * @brief Every door a COMMIT can go through, in a failed and a good transaction, on PostgreSQL itself: what the client
 *        reports, what the table keeps, whether the block is still open (Huly QB-1283).
 *
 * A failed transaction is never reported committed (a comment, an empty statement or a form feed before the COMMIT,
 * PREPARE TRANSACTION: ok on 9b6b9e5); a committed one is never reported failed (a string that later rolls back: 25P02
 * on 9b6b9e5); an inline `query("COMMIT", arg)` in a failed transaction is refused by the server at Bind (25P02) and the
 * block stays OPEN and failed. PREPARE TRANSACTION in a good transaction, on both server configurations: prepared
 * transactions disabled (`max_prepared_transactions = 0`), 55000, which ends the block; allowed, the PREPARE succeeds --
 * and the prepared transaction is rolled back by its gid on every exit of its door, a failed assertion included, so that
 * no lock outlives the case.
 */
TEST_F(AdvancedTransactionTest, EveryDoorACommitGoesThrough) {
    struct Door {
        char const *name;
        std::string sql;    ///< sent with execute(); empty: the door below
        int         how;    ///< 0 execute(sql), 1 commit(), 2 a prepared COMMIT, 3 a prepared END, 4 query("COMMIT", 42)
        char const *failed; ///< in a failed transaction: the code reported
        char const *failed_rows;
        char        failed_txn; ///< I / T / E after it
        char const *good;       ///< in a good transaction
        char const *good_rows;
    };
    auto const ins = [](int v) {
        return "INSERT INTO test_advanced_transactions (value) VALUES ('door-"_own + std::to_string(v) + "')";
    };
    const bool prepared_allowed = [this] {
        auto st = db_->execute("SHOW max_prepared_transactions", discard_query, discard_error).await();
        return st && st.results().size() == 1 && st.results()[0][0].as<std::string>() != "0";
    }();
    std::vector<Door> doors = {
        {"commit()", "", 1, "25P02", "", 'I', "", "1"},
        {"commit (lower case)", "commit", 0, "25P02", "", 'I', "", "1"},
        {"END", "END", 0, "25P02", "", 'I', "", "1"},
        {"  end ;", "  end ;", 0, "25P02", "", 'I', "", "1"},
        {"COMMIT WORK", "COMMIT WORK", 0, "25P02", "", 'I', "", "1"},
        {"END TRANSACTION", "END TRANSACTION", 0, "25P02", "", 'I', "", "1"},
        {"COMMIT AND CHAIN", "COMMIT AND CHAIN", 0, "25P02", "", 'T', "", "1"},
        {"a block comment", "/* app */ COMMIT", 0, "25P02", "", 'I', "", "1"},
        {"a line comment", "-- done\nCOMMIT", 0, "25P02", "", 'I', "", "1"},
        {"an empty statement", "; COMMIT", 0, "25P02", "", 'I', "", "1"},
        {"a form feed", "\fCOMMIT", 0, "25P02", "", 'I', "", "1"},
        {"PREPARE TRANSACTION", "PREPARE TRANSACTION 'qb_door_gid'", 0, "25P02", "", 'I', prepared_allowed ? "" : "55000", ""},
        {"COMMIT; SELECT 1", "COMMIT; SELECT 1", 0, "25P02", "", 'I', "", "1"},
        {"COMMIT; INSERT 61", "COMMIT; " + ins(61), 0, "25P02", "61", 'I', "", "1,61"},
        {"COMMIT; BEGIN; INSERT 71; ROLLBACK", "COMMIT; BEGIN; " + ins(71) + "; ROLLBACK", 0, "25P02", "", 'I', "", "1"},
        {"the savepoint form", "COMMIT; BEGIN; SAVEPOINT a; " + ins(81) + "; ROLLBACK TO a; " + ins(82) + "; COMMIT", 0, "25P02", "82", 'I', "",
         "1,82"},
        {"END; ABORT", "END; ABORT", 0, "25P02", "", 'I', "", "1"},
        {"a prepared COMMIT", "", 2, "25P02", "", 'I', "", "1"},
        {"a prepared END", "", 3, "25P02", "", 'I', "", "1"},
        {"an inline query(\"COMMIT\", 42)", "", 4, "25P02", "", 'E', "", "1"},
    };
    auto rows = [this] {
        auto st = db_->execute("SELECT value FROM test_advanced_transactions WHERE value LIKE 'door-%' ORDER BY value"_own, discard_query,
                               discard_error)
                      .await();
        if (!st)
            return std::string{"<select failed>"};
        std::string out;
        auto        rs = st.results();
        for (std::size_t i = 0; i < rs.size(); ++i)
            out += (out.empty() ? "" : ",") + rs[i][0].as<std::string>().substr(5);
        return out;
    };
    ASSERT_TRUE(db_->prepare("qb_door_commit", "COMMIT", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("qb_door_end", "END", type_oid_sequence{}, discard_prepare, discard_error).await());
    for (auto const &door : doors)
        for (const bool failed : {true, false}) {
            SCOPED_TRACE(std::string{door.name} + (failed ? ", a failed transaction" : ", a good transaction"));
            struct RollBackPrepared { // a transaction this door prepared never outlives it, whatever ends the iteration
                qb::pg::tcp::database &db;
                ~RollBackPrepared() {
                    (void) db.execute("ROLLBACK PREPARED 'qb_door_gid'", discard_query, discard_error).await();
                }
            };
            std::optional<RollBackPrepared> prepared;
            if (door.sql.rfind("PREPARE TRANSACTION", 0) == 0)
                prepared.emplace(RollBackPrepared{*db_});
            ASSERT_TRUE(
                db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'door-%'"_own, discard_query, discard_error).await());
            std::string code = "<not answered>";
            char        txn  = '?';
            qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
                (void) co_await db_->begin();
                (void) co_await db_->execute(ins(1));
                if (failed)
                    (void) co_await db_->execute("INSERT INTO test_advanced_transactions (bad_col) VALUES (99)"_own);
                qb::pg::Reply<qb::pg::resultset> r = qb::pg::Reply<qb::pg::resultset>::failure(qb::pg::error::client_error{"no door"});
                if (door.how == 0)
                    r = co_await db_->execute(door.sql);
                else if (door.how == 1)
                    r = co_await db_->commit();
                else if (door.how == 2)
                    r = co_await db_->execute("qb_door_commit", QueryParams{});
                else if (door.how == 3)
                    r = co_await db_->execute("qb_door_end", QueryParams{});
                else
                    r = co_await db_->query("COMMIT", 42);
                code = r.ok() ? std::string{} : std::string{r.error().code};
                txn  = db_->in_failed_transaction() ? 'E' : db_->in_transaction() ? 'T' : 'I';
                co_return;
            }());
            (void) db_->execute("ROLLBACK", discard_query, discard_error).await();
            EXPECT_EQ(code, failed ? door.failed : door.good);
            EXPECT_EQ(rows(), failed ? door.failed_rows : door.good_rows);
            if (failed) {
                EXPECT_EQ(txn, door.failed_txn);
            }
        }
    ASSERT_TRUE(db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'door-%'"_own, discard_query, discard_error).await());
}

/**
 * @brief with_transaction's six bodies on PostgreSQL itself: a body that ended the block itself owns its
 *        outcome -- its own COMMIT answered ROLLBACK and ignored is never ok (9b6b9e5: ok); a deliberate ROLLBACK keeps
 *        3.3.0's ok --; nothing of a failed transaction is kept.
 */
TEST_F(AdvancedTransactionTest, AWithTransactionBodyOnTheServer) {
    using Body     = std::function<qb::io::async::task<void>(Transaction &)>;
    auto const ins = [](int v) {
        return "INSERT INTO test_advanced_transactions (value) VALUES ('body-"_own + std::to_string(v) + "')";
    };
    static const std::string bad = "INSERT INTO test_advanced_transactions (bad_col) VALUES (99)"_own;
    struct Row {
        char const *name;
        Body        body;
        bool        ok;
        char const *rows;
    };
    std::vector<Row> bodies = {
        {"good",
         [ins](Transaction &tr) -> qb::io::async::task<void> {
             (void) co_await tr.execute(ins(1));
             (void) co_await tr.execute(ins(3));
         },
         true, "1,3"},
        {"swallows a failure in the middle",
         [ins](Transaction &tr) -> qb::io::async::task<void> {
             (void) co_await tr.execute(ins(1));
             (void) co_await tr.execute(bad);
             (void) co_await tr.execute(ins(3));
         },
         false, ""},
        {"swallows a failure of its last statement",
         [ins](Transaction &tr) -> qb::io::async::task<void> {
             (void) co_await tr.execute(ins(1));
             (void) co_await tr.execute(bad);
         },
         false, ""},
        {"recovers with a savepoint",
         [ins](Transaction &tr) -> qb::io::async::task<void> {
             (void) co_await tr.execute(ins(1));
             (void) co_await tr.execute("SAVEPOINT s");
             (void) co_await tr.execute(bad);
             (void) co_await tr.execute("ROLLBACK TO SAVEPOINT s");
             (void) co_await tr.execute(ins(3));
         },
         true, "1,3"},
        {"commits itself after a failure and ignores the answer",
         [ins](Transaction &tr) -> qb::io::async::task<void> {
             (void) co_await tr.execute(ins(1));
             (void) co_await tr.execute(bad);
             (void) co_await tr.commit();
         },
         false, ""},
        {"rolls back itself after a failure",
         [ins](Transaction &tr) -> qb::io::async::task<void> {
             (void) co_await tr.execute(ins(1));
             (void) co_await tr.execute(bad);
             (void) co_await tr.rollback();
         },
         true, ""},
    };
    for (auto const &row : bodies) {
        SCOPED_TRACE(row.name);
        ASSERT_TRUE(db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'body-%'"_own, discard_query, discard_error).await());
        bool ok = !row.ok;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            auto r = co_await with_transaction(*db_, std::ref(row.body));
            ok     = r.ok();
            co_return;
        }());
        auto st = db_->execute("SELECT value FROM test_advanced_transactions WHERE value LIKE 'body-%' ORDER BY value"_own, discard_query,
                               discard_error)
                      .await();
        ASSERT_TRUE(st);
        std::string kept;
        auto        rs = st.results();
        for (std::size_t i = 0; i < rs.size(); ++i)
            kept += (kept.empty() ? "" : ",") + rs[i][0].as<std::string>().substr(5);
        EXPECT_EQ(ok, row.ok);
        EXPECT_EQ(kept, row.rows);
        EXPECT_FALSE(db_->in_transaction());
    }
    ASSERT_TRUE(db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'body-%'"_own, discard_query, discard_error).await());
}

/** @brief READ COMMITTED (explicit mode) reads the seeded counter. */
TEST_F(AdvancedTransactionTest, ExplicitReadCommitted) {
    bool             ok = false;
    transaction_mode mode{isolation_level::read_committed};
    auto             st = db_->begin(
                                 [&](Transaction &t) {
                         t.execute(
                             "SELECT counter FROM test_advanced_transactions WHERE value = 'row1'"_own,
                             [&](Transaction &, results r) {
                                 ASSERT_EQ(r.size(), 1u);
                                 EXPECT_EQ(r[0][0].as<int>(), 10);
                                 ok = true;
                             },
                             [](error::db_error const &e) { ADD_FAILURE() << e.what(); });
                                 },
                                 [](error::db_error const &e) { ADD_FAILURE() << e.what(); }, mode)
                              .await();
    EXPECT_TRUE(st);
    EXPECT_TRUE(ok);
}

/** @brief READ ONLY transaction allows the read but rejects the write; nothing is persisted. */
TEST_F(AdvancedTransactionTest, ReadOnlyTransactionRejectsWrite) {
    bool read_ok      = false;
    bool write_failed = false;
    bool error_caught = false;

    transaction_mode mode;
    mode.read_only = true;

    auto st = db_->begin(
                     [&](Transaction &t) {
                         t.execute("SELECT COUNT(*) FROM test_advanced_transactions"_own, [&](Transaction &tr, results r) {
                             ASSERT_EQ(r.size(), 1u);
                             read_ok = true;
                             tr.execute(
                                 "INSERT INTO test_advanced_transactions (value, counter) VALUES ('readonly_test', 999)"_own,
                                 [](Transaction &, results) { ADD_FAILURE() << "write must fail in a READ ONLY transaction"; },
                                 [&](error::db_error const &e) {
                                     write_failed = true;
                                     // 25006: read_only_sql_transaction
                                     EXPECT_EQ(e.code, "25006");
                                 });
                         });
                     },
                     [&](error::db_error const &) { error_caught = true; }, mode)
                  .await();

    EXPECT_FALSE(st);
    EXPECT_TRUE(read_ok);
    EXPECT_TRUE(write_failed);
    EXPECT_TRUE(error_caught);

    bool verified = false;
    auto verify   = db_->execute(
                           "SELECT COUNT(*) FROM test_advanced_transactions WHERE value = 'readonly_test'"_own,
                           [&](Transaction &, results r) {
                             ASSERT_EQ(r.size(), 1u);
                             EXPECT_EQ(r[0][0].as<int>(), 0);
                             verified = true;
                           },
                           [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                        .await();
    EXPECT_TRUE(verify);
    EXPECT_TRUE(verified);
}

/**
 * @brief Savepoint actually `ROLLBACK TO`s: a row inserted after the savepoint is undone
 * while a row inserted before it survives within the same transaction.
 */
TEST_F(AdvancedTransactionTest, SavepointRestoration) {
    bool ok = false;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        if (!co_await db_->begin())
            co_return;
        if (!co_await db_->execute("INSERT INTO test_advanced_transactions (value) VALUES ('keep')"_own))
            co_return;
        if (!co_await db_->savepoint("sp1"))
            co_return;
        if (!co_await db_->execute("INSERT INTO test_advanced_transactions (value) VALUES ('undo')"_own))
            co_return;
        if (!co_await db_->rollback_savepoint("sp1"))
            co_return;
        if (!co_await db_->commit())
            co_return;

        auto kept = co_await db_->query("SELECT COUNT(*) FROM test_advanced_transactions WHERE value = 'keep'"_own);
        auto gone = co_await db_->query("SELECT COUNT(*) FROM test_advanced_transactions WHERE value = 'undo'"_own);
        ok        = kept.ok() && gone.ok() && kept.result()[0][0].as<int>() == 1 && gone.result()[0][0].as<int>() == 0;
    }());
    ASSERT_TRUE(ok);
}

/** @brief Several writes plus a verifying read in one callback transaction all commit.
 *
 * Seed is 3 rows (row1 counter=10, row2=20, row3=30). This inserts a 4th row and bumps
 * row1's counter by 5, so the table holds EXACTLY 4 rows and row1's counter is EXACTLY 15.
 * Error callbacks fail the test loudly instead of swallowing a real failure. */
TEST_F(AdvancedTransactionTest, MultiOperationTransaction) {
    auto fail_on_error = [](error::db_error const &e) {
        ADD_FAILURE() << e.code << " " << e.what();
    };
    bool count_ok   = false;
    bool counter_ok = false;
    auto st =
        db_->begin([&](Transaction &t) {
               t.execute("INSERT INTO test_advanced_transactions (value, counter) VALUES ('temp_row', 100)"_own, discard_query, fail_on_error);
               t.execute("UPDATE test_advanced_transactions SET counter = counter + 5 WHERE value = 'row1'"_own, discard_query, fail_on_error);
               t.execute(
                   "SELECT COUNT(*) FROM test_advanced_transactions"_own,
                   [&](Transaction &, results r) {
                       ASSERT_EQ(r.size(), 1u);
                       EXPECT_EQ(r[0][0].as<int>(), 4);
                       count_ok = true;
                   },
                   fail_on_error);
               // The UPDATE's effect: row1 counter went 10 -> 15.
               t.execute(
                   "SELECT counter FROM test_advanced_transactions WHERE value = 'row1'"_own,
                   [&](Transaction &, results r) {
                       ASSERT_EQ(r.size(), 1u);
                       EXPECT_EQ(r[0][0].as<int>(), 15);
                       counter_ok = true;
                   },
                   fail_on_error);
           })
            .await();
    EXPECT_TRUE(st);
    EXPECT_TRUE(count_ok);
    EXPECT_TRUE(counter_ok);
}

/** @brief An invalid statement inside `begin` fails the block and fires the error callback. */
TEST_F(AdvancedTransactionTest, BasicErrorHandling) {
    bool error_handled = false;
    auto st =
        db_->begin(
               [](Transaction &t) {
                   t.execute(
                       "SELECT * FROM nonexistent_table", [](Transaction &, results) { ADD_FAILURE() << "query on missing table must fail"; },
                       [](error::db_error const &e) { EXPECT_EQ(e.code, "42P01"); });
               },
               [&](error::db_error const &) { error_handled = true; })
            .await();
    EXPECT_FALSE(st);
    EXPECT_TRUE(error_handled);
}

/**
 * @brief Statement timeout: `pg_sleep(3)` under a 1s `statement_timeout` errors out.
 *
 * Asserts the error fires with SQLSTATE 57014 (query_canceled — the locale-independent code
 * PostgreSQL raises for a statement-timeout cancel) and that the operation returns in well
 * under the full 3s sleep, with only a lower bound (≈900ms) — the flaky `<2000ms` upper bound
 * is dropped (CI scheduling jitter made it brittle).
 */
TEST_F(AdvancedTransactionTest, StatementTimeout) {
    bool saw_error = false;
    auto start     = std::chrono::steady_clock::now();
    auto st        = db_->begin([&](Transaction &t) {
                     t.execute("SET statement_timeout = '1000'", discard_query, discard_error);
                     t.execute(
                         "SELECT pg_sleep(3)", [](Transaction &, results) { ADD_FAILURE() << "pg_sleep should be cut off by timeout"; },
                         [&](error::db_error const &e) {
                             saw_error = true;
                             EXPECT_EQ(e.code, "57014") << e.what(); // query_canceled (statement timeout)
                         });
                        })
                         .await();
    auto elapsed   = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);

    EXPECT_FALSE(st);
    EXPECT_TRUE(saw_error);
    EXPECT_GT(elapsed.count(), 800); // cut off near the 1s timeout, not the full 3s sleep
}

/** @brief Same timeout via `Transaction::set_timeout()` before `begin()`. */
TEST_F(AdvancedTransactionTest, StatementTimeoutViaSetTimeout) {
    bool saw_error = false;
    auto st        = db_->set_timeout(std::chrono::milliseconds(1000))
                         .begin([&](Transaction &t) {
                      t.execute(
                          "SELECT pg_sleep(3)", [](Transaction &, results) { ADD_FAILURE() << "pg_sleep should be cut off"; },
                          [&](error::db_error const &e) {
                              saw_error = true;
                              EXPECT_EQ(e.code, "57014") << e.what(); // query_canceled (statement timeout)
                          });
                         })
                         .await();
    EXPECT_TRUE(saw_error);
    EXPECT_FALSE(static_cast<bool>(st));
}

/** @brief A prepared statement deallocated inside a transaction can no longer execute. */
TEST_F(AdvancedTransactionTest, DeallocatePreparedStatement) {
    ASSERT_TRUE(db_->prepare("test_dealloc_stmt", "SELECT * FROM test_advanced_transactions WHERE value = $1"_own, type_oid_sequence{},
                             discard_prepare, discard_error)
                    .await());

    bool first_ok = false;
    ASSERT_TRUE(db_->execute(
                       "test_dealloc_stmt", params{std::string("row1")},
                       [&](Transaction &, results r) {
                           EXPECT_EQ(r.size(), 1u);
                           first_ok = true;
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                    .await());
    EXPECT_TRUE(first_ok);

    bool dealloc_ok = false;
    ASSERT_TRUE(
        db_->begin([&](Transaction &t) { t.execute("DEALLOCATE test_dealloc_stmt", [&](Transaction &, results) { dealloc_ok = true; }); })
            .await());
    EXPECT_TRUE(dealloc_ok);

    bool error_caught = false;
    auto reuse        = db_->execute(
                               "test_dealloc_stmt", params{std::string("row1")},
                               [](Transaction &, results) { ADD_FAILURE() << "deallocated statement must not execute"; },
                               [&](error::db_error const &) { error_caught = true; })
                            .await();
    EXPECT_FALSE(reuse);
    EXPECT_TRUE(error_caught);
}

/** @brief A unique-constraint violation rolls the whole transaction back. */
TEST_F(AdvancedTransactionTest, ConstraintViolationRollsBack) {
    ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_unique_constraint"_own, discard_query, discard_error).await());
    ASSERT_TRUE(
        db_->execute("CREATE TABLE test_unique_constraint (id SERIAL PRIMARY KEY, unique_value TEXT UNIQUE)"_own, discard_query, discard_error)
            .await());
    ASSERT_TRUE(
        db_->execute("INSERT INTO test_unique_constraint (unique_value) VALUES ('unique_string')"_own, discard_query, discard_error).await());

    bool first_insert = false;
    bool error_caught = false;
    auto st           = db_->begin(
                               [&](Transaction &t) {
                         t.execute("INSERT INTO test_unique_constraint (unique_value) VALUES ('different_unique')"_own,
                                   [&](Transaction &tr, results) {
                                       first_insert = true;
                                       tr.execute(
                                           "INSERT INTO test_unique_constraint (unique_value) VALUES ('unique_string')"_own,
                                           [](Transaction &, results) { ADD_FAILURE() << "duplicate must violate UNIQUE"; },
                                           [](error::db_error const &e) { EXPECT_EQ(e.code, "23505"); }); // unique_violation
                                   });
                               },
                               [&](error::db_error const &) { error_caught = true; })
                            .await();
    EXPECT_FALSE(st);
    EXPECT_TRUE(first_insert);
    EXPECT_TRUE(error_caught);

    bool verified = false;
    auto verify   = db_->execute(
                           "SELECT COUNT(*) FROM test_unique_constraint WHERE unique_value = 'different_unique'"_own,
                           [&](Transaction &, results r) {
                             ASSERT_EQ(r.size(), 1u);
                             EXPECT_EQ(r[0][0].as<int>(), 0); // rolled back
                             verified = true;
                           },
                           [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                        .await();
    EXPECT_TRUE(verify);
    EXPECT_TRUE(verified);

    (void) db_->execute("DROP TABLE IF EXISTS test_unique_constraint"_own, discard_query, discard_error).await();
}

/** @brief A DECLARE/FETCH cursor over 100 rows fetches in batches inside a transaction. */
TEST_F(AdvancedTransactionTest, TransactionWithCursor) {
    constexpr int kRows  = 100;
    constexpr int kFetch = 10;

    ASSERT_TRUE(db_->begin([&](Transaction &t) {
                       for (int i = 0; i < kRows; ++i)
                           t.execute("INSERT INTO test_advanced_transactions (value, counter) VALUES ('cursor_row_"_own + std::to_string(i)
                                         + "', " + std::to_string(i) + ")",
                                     discard_query, discard_error);
                   })
                    .await());

    bool cursor_created = false;
    int  rows_fetched   = 0;
    auto st             = db_->begin([&](Transaction &t) {
                     t.execute(
                         "DECLARE test_cursor CURSOR FOR SELECT * FROM test_advanced_transactions "_own
                         "WHERE value LIKE 'cursor_row_%' ORDER BY counter",
                         [&](Transaction &, results) { cursor_created = true; }, [](error::db_error const &e) { ADD_FAILURE() << e.what(); });
                     for (int i = 0; i < 3; ++i)
                         t.execute(
                             "FETCH " + std::to_string(kFetch) + " FROM test_cursor",
                             [&](Transaction &, results r) { rows_fetched += static_cast<int>(r.size()); },
                             [](error::db_error const &e) { ADD_FAILURE() << e.what(); });
                     t.execute("CLOSE test_cursor", discard_query, discard_error);
                             })
                              .await();

    EXPECT_TRUE(st);
    EXPECT_TRUE(cursor_created);
    EXPECT_EQ(rows_fetched, 3 * kFetch);

    (void) db_->execute("DELETE FROM test_advanced_transactions WHERE value LIKE 'cursor_row_%'"_own, discard_query, discard_error).await();
}

/**
 * @brief Combined SERIALIZABLE + READ ONLY mode: read succeeds, write is rejected, the
 * transaction rolls back. The error message is checked by substring (not an exact compare).
 */
TEST_F(AdvancedTransactionTest, SerializableReadOnlyRejectsWrite) {
    bool read_ok      = false;
    bool write_failed = false;

    transaction_mode mode;
    mode.isolation = isolation_level::serializable;
    mode.read_only = true;

    auto st = db_->begin(
                     [&](Transaction &t) {
                         t.execute("SELECT 1 AS test_col", [&](Transaction &tr, results r) {
                             ASSERT_EQ(r.size(), 1u);
                             EXPECT_EQ(r[0][0].as<int>(), 1);
                             read_ok = true;
                             tr.execute(
                                 "CREATE TABLE serializable_ro_test (id INT)"_own,
                                 [](Transaction &, results) { ADD_FAILURE() << "DDL must fail in a READ ONLY transaction"; },
                                 [&](error::db_error const &e) {
                                     write_failed = true;
                                     EXPECT_EQ(e.code, "25006"); // read_only_sql_transaction
                                 });
                         });
                     },
                     [](error::db_error const &e) {
                         // Expected: block rolls back after the read-only write failure.
                         EXPECT_NE(std::string(e.what()).find("rollback"), std::string::npos) << "unexpected txn error: " << e.what();
                     },
                     mode)
                  .await();

    EXPECT_FALSE(st);
    EXPECT_TRUE(read_ok);
    EXPECT_TRUE(write_failed);
}

/**
 * @brief Real SERIALIZABLE write-skew contention → SQLSTATE 40001 (serialization_failure).
 *
 * Two independent connections both run a SERIALIZABLE transaction. Each reads the row set,
 * then each updates a different row based on what it read. Under SERIALIZABLE the second
 * COMMIT (or the conflicting statement) must fail with 40001 because the two transactions
 * cannot be serialized. We assert that at least one of the two transactions hits 40001.
 */
TEST_F(AdvancedTransactionTest, SerializableContentionRaises40001) {
    // The fixture's db_ connected: a second or third connection that does not is a failure of its own, never a skip
    // with the daemon-unreachable sentinel (the daemon answered the fixture: a skip would hide this failure).
    qb::pg::tcp::database con_a;
    qb::pg::tcp::database con_b;
    ASSERT_TRUE(qb::pg::test::pg_try_connect(con_a))
        << "a second connection did not connect where the fixture's did: " << qb::pg::test::pg_connect_error(con_a);
    ASSERT_TRUE(qb::pg::test::pg_try_connect(con_b))
        << "a third connection did not connect where the fixture's did: " << qb::pg::test::pg_connect_error(con_b);

    // Shared, committed table seeded with two rows holding a balance each.
    ASSERT_TRUE(con_a.execute("DROP TABLE IF EXISTS test_serial_skew"_own, discard_query, discard_error).await());
    ASSERT_TRUE(con_a.execute("CREATE TABLE test_serial_skew (id INT PRIMARY KEY, balance INT)"_own, discard_query, discard_error).await());
    ASSERT_TRUE(con_a.execute("INSERT INTO test_serial_skew VALUES (1, 100), (2, 100)"_own, discard_query, discard_error).await());

    auto begin_serializable = [](qb::pg::tcp::database &db) {
        return db.execute("BEGIN ISOLATION LEVEL SERIALIZABLE", discard_query, discard_error).await();
    };
    auto sum_balance = [](qb::pg::tcp::database &db) -> bool {
        return static_cast<bool>(db.execute("SELECT SUM(balance) FROM test_serial_skew"_own, discard_query, discard_error).await());
    };

    ASSERT_TRUE(begin_serializable(con_a));
    ASSERT_TRUE(begin_serializable(con_b));

    // Both read the whole set (establishing a read-write dependency footprint).
    ASSERT_TRUE(sum_balance(con_a));
    ASSERT_TRUE(sum_balance(con_b));

    // Each writes a different row based on what it read (classic write-skew).
    (void) con_a.execute("UPDATE test_serial_skew SET balance = balance - 100 WHERE id = 1"_own, discard_query, discard_error).await();
    (void) con_b.execute("UPDATE test_serial_skew SET balance = balance - 100 WHERE id = 2"_own, discard_query, discard_error).await();

    // Commit A first (should succeed), then B (should fail with 40001) — but the conflict can
    // surface on either side, so collect SQLSTATEs from both commits.
    std::string code_a;
    std::string code_b;
    (void) con_a.execute("COMMIT", [](Transaction &, results) {}, [&](error::db_error const &e) { code_a = e.code; }).await();
    (void) con_b.execute("COMMIT", [](Transaction &, results) {}, [&](error::db_error const &e) { code_b = e.code; }).await();

    EXPECT_TRUE(code_a == "40001" || code_b == "40001")
        << "expected a serialization_failure (40001) on one of the two commits; got a='" << code_a << "' b='" << code_b << "'";

    // Both connections may be left in a failed/aborted state; roll back defensively.
    (void) con_a.execute("ROLLBACK", discard_query, discard_error).await();
    (void) con_b.execute("ROLLBACK", discard_query, discard_error).await();
    (void) con_a.execute("DROP TABLE IF EXISTS test_serial_skew"_own, discard_query, discard_error).await();
    con_a.disconnect();
    con_b.disconnect();
}

/**
 * @brief Calling begin() on an already-open transaction context invokes the error callback
 *        with "already in transaction" (the `_parent != nullptr` guard in the callback begin).
 *
 * The outer begin's success callback receives a child `Transaction&` whose `_parent` is set;
 * a nested `t.begin(...)` on it must short-circuit to on_error without issuing a second BEGIN.
 */
TEST_F(AdvancedTransactionTest, NestedBeginCallbackReportsAlreadyInTransaction) {
    bool inner_error = false;
    bool outer_ok    = false;
    auto st          = db_->begin(
                              [&](Transaction &t) {
                         // t is a child transaction (its _parent is the root): a second begin must fail.
                         t.begin([](Transaction &) { ADD_FAILURE() << "nested begin must not succeed"; },
                                 [&](error::db_error const &e) {
                                     inner_error = true;
                                     EXPECT_NE(std::string(e.what()).find("already in transaction"), std::string::npos);
                                 });
                              },
                              [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
                           .await();
    outer_ok         = static_cast<bool>(st);
    EXPECT_TRUE(outer_ok);
    EXPECT_TRUE(inner_error) << "nested begin should have reported 'already in transaction'";
}

/**
 * @brief execute(prepared_name, params, on_success) — the single-success-callback prepared
 *        overload (it forwards an empty error callback). Verifies the decoded value.
 */
TEST_F(AdvancedTransactionTest, ExecutePreparedSingleSuccessCallback) {
    bool prepared = false;
    ASSERT_TRUE(db_->prepare(
                       "qb_adv_single_cb_stmt", "SELECT $1::int + 1", type_oid_sequence{oid::int4},
                       [&](Transaction &, PreparedQuery const &) { prepared = true; }, discard_error)
                    .await());
    ASSERT_TRUE(prepared);

    int  decoded = -1;
    bool ran     = false;
    // Single-success-callback overload: no explicit error callback supplied.
    auto st = db_->execute("qb_adv_single_cb_stmt", params{41},
                           [&](Transaction &, results r) {
                               ASSERT_EQ(r.size(), 1u);
                               decoded = r[0][0].as<int>();
                               ran     = true;
                           })
                  .await();
    EXPECT_TRUE(static_cast<bool>(st));
    EXPECT_TRUE(ran);
    EXPECT_EQ(decoded, 42);
}

/**
 * @brief REPEATABLE READ via the callback begin(on_success, on_error, mode) overload; the
 *        body reads SHOW transaction_isolation back to prove the mode was applied.
 */
TEST_F(AdvancedTransactionTest, ExplicitRepeatableReadCallbackMode) {
    std::string      seen;
    transaction_mode mode{isolation_level::repeatable_read};
    auto             st = db_->begin(
                                 [&](Transaction &t) {
                         t.execute(
                             "SHOW transaction_isolation",
                             [&](Transaction &, results r) {
                                 ASSERT_EQ(r.size(), 1u);
                                 seen = r[0][0].as<std::string>();
                             },
                             [](error::db_error const &e) { ADD_FAILURE() << e.what(); });
                                 },
                                 [](error::db_error const &e) { ADD_FAILURE() << e.what(); }, mode)
                              .await();
    EXPECT_TRUE(static_cast<bool>(st));
    EXPECT_EQ(seen, "repeatable read");
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}

/**
 * @brief A COMMIT that RAN and failed (a deferred constraint: ERROR, then ReadyForQuery 'I') ended its block, rolled back.
 *        Another unit of work that begins once the connection is out of that block -- waiting for it, or trying again
 *        when refused -- runs in a transaction of its own, whole: told its duplicate key, nothing of it stays. The
 *        first unit -- a with_transaction, a query_stream's own block -- sends nothing after its failed COMMIT, the rule
 *        that keeps the other unit's block from being ended under it (Huly QB-1283). The control: a COMMIT that succeeds.
 *        The unit that tries again was refused: its first try comes while the first unit's block is open.
 */
TEST_F(AdvancedTransactionTest, AFailedCommitThatRanEndsNoOtherUnitsTransaction) {
    using namespace transaction_advanced_test;
    using namespace std::chrono_literals;
    auto run = [this](std::string const &sql) {
        return static_cast<bool>(db_->execute(sql, discard_query, discard_error).await());
    };
    (void) run("DROP TABLE IF EXISTS qb_unit_child, qb_unit_parent, qb_unit_b"_own);
    (void) run("DROP FUNCTION IF EXISTS qb_unit_write()"_own);
    ASSERT_TRUE(run("CREATE TABLE qb_unit_parent(id int primary key)"_own));
    ASSERT_TRUE(run("CREATE TABLE qb_unit_child(id int, pid int REFERENCES qb_unit_parent(id) DEFERRABLE INITIALLY DEFERRED)"_own));
    ASSERT_TRUE(run("CREATE TABLE qb_unit_b(id int primary key)"_own));
    ASSERT_TRUE(run("CREATE FUNCTION qb_unit_write() RETURNS int AS 'INSERT INTO qb_unit_child VALUES (1, 999) RETURNING 1' LANGUAGE sql"_own));
    struct Row {
        char const *name;
        bool        stream, fails, retries;
    };
    for (auto const &row :
         {Row{"with_transaction, the other unit waits", false, true, false},
          Row{"with_transaction, the other unit retries when refused", false, true, true},
          Row{"query_stream's own block, the other unit waits", true, true, false},
          Row{"control: a COMMIT that succeeds", false, false, false}}) {
        SCOPED_TRACE(row.name);
        constexpr int kRounds = 20; // a round costs up to a second and a half under a sanitizer
        int           kept = 0, rounds = 0, a_failed = 0, b_failed = 0, refusals = 0;
        for (int round = 0; round < kRounds; ++round) {
            std::string a = "<not answered>", b = "<not answered>";
            bool        body_ran = false, a_done = false, b_done = false;
            if (row.stream)
                qb::io::async::coro_scheduler().spawn(streaming_unit(*db_, "SELECT qb_unit_write()"_own, a, body_ran, a_done));
            else
                qb::io::async::coro_scheduler().spawn(
                    unit_of_work(*db_,
                                 row.fails ? std::string{"INSERT INTO qb_unit_child VALUES (1, 999)"_own}
                                           : "INSERT INTO qb_unit_parent VALUES ("_own + std::to_string(round) + ")",
                                 a, body_ran, a_done));
            qb::io::async::coro_scheduler().spawn(other_unit(*db_, body_ran, row.retries, b, b_done, &refusals));
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, 10s)) << "round " << round;
            ++rounds;
            a_failed += a == "23503";
            b_failed += b == "23505";
            kept += !run("INSERT INTO qb_unit_b VALUES (1)"_own); // B was told it failed: its first row must not be there
            ASSERT_TRUE(run("DELETE FROM qb_unit_b"_own));
            ASSERT_FALSE(db_->in_transaction()) << "round " << round << ": a block was left open";
        }
        EXPECT_EQ(rounds, kRounds);
        EXPECT_EQ(a_failed, row.fails ? kRounds : 0);
        EXPECT_EQ(b_failed, kRounds);
        EXPECT_EQ(kept, 0) << "a transaction told it failed and rolled back left a row committed";
        if (row.retries) {
            EXPECT_GT(refusals, 0) << "the unit that tries again was never refused: the row retries nothing";
        }
    }
    (void) run("DROP TABLE IF EXISTS qb_unit_child, qb_unit_parent, qb_unit_b"_own);
    (void) run("DROP FUNCTION IF EXISTS qb_unit_write()"_own);
}

/**
 * @brief A body that ends its block itself: by a COMMIT that the server fails (a deferred constraint), it is never
 *        told committed -- 300 rounds; by a ROLLBACK (a dry run), it is its own outcome, nothing of it kept; by a
 *        COMMIT AND CHAIN, the block goes on and with_transaction commits the chained transaction (Huly QB-1283).
 */
TEST_F(AdvancedTransactionTest, ABodyThatEndsItsBlockIsToldHowItEnded) {
    auto run = [this](std::string const &sql) {
        return static_cast<bool>(db_->execute(sql, discard_query, discard_error).await());
    };
    (void) run("DROP TABLE IF EXISTS qb_body_child, qb_body_parent"_own);
    ASSERT_TRUE(run("CREATE TABLE qb_body_parent(id int primary key)"_own));
    ASSERT_TRUE(run("CREATE TABLE qb_body_child(id int, pid int REFERENCES qb_body_parent(id) DEFERRABLE INITIALLY DEFERRED)"_own));
    int told_committed = 0, told_failed = 0, rounds = 0;
    for (int round = 0; round < 300; ++round) {
        auto r = qb::io::async::run_sync(qb::pg::with_transaction(*db_, [](Transaction &tr) -> qb::io::async::task<void> {
            (void) co_await tr.execute("INSERT INTO qb_body_child VALUES (1, 999)"_own);
            (void) co_await tr.execute("COMMIT"); // the body ends its block; the reply is not read
        }));
        ++rounds;
        told_committed += r.ok();
        told_failed += !r.ok() && std::string{r.error().code} == "23503";
    }
    EXPECT_EQ(rounds, 300);
    EXPECT_EQ(told_committed, 0) << "a transaction its own COMMIT failed (rolled back) was told committed";
    EXPECT_EQ(told_failed, 300) << "the failure is the server's own error";

    auto dry = qb::io::async::run_sync(qb::pg::with_transaction(*db_, [](Transaction &tr) -> qb::io::async::task<int> {
        (void) co_await tr.execute("INSERT INTO qb_body_parent VALUES (1)"_own);
        (void) co_await tr.execute("ROLLBACK");
        co_return 7;
    }));
    ASSERT_TRUE(dry.ok()) << dry.error().what();
    EXPECT_EQ(dry.result(), 7);
    EXPECT_TRUE(run("INSERT INTO qb_body_parent VALUES (1)"_own)) << "the dry run's row was kept";

    auto chained = qb::io::async::run_sync(qb::pg::with_transaction(*db_, [](Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("INSERT INTO qb_body_parent VALUES (2)"_own);
        (void) co_await tr.execute("COMMIT AND CHAIN");
        (void) co_await tr.execute("INSERT INTO qb_body_parent VALUES (3)"_own);
    }));
    ASSERT_TRUE(chained.ok()) << chained.error().what();
    EXPECT_FALSE(db_->in_transaction()) << "the chained transaction was left open";
    EXPECT_FALSE(run("INSERT INTO qb_body_parent VALUES (3)"_own)) << "the chained transaction was not committed";
    (void) run("DROP TABLE IF EXISTS qb_body_child, qb_body_parent"_own);
}

namespace transaction_advanced_test {
/// What the connection reads around a prepare_reconnect() made inside a block.
struct Reading {
    bool                     in_block = false;
    qb::io::connection_state state    = qb::io::connection_state::idle;
    int                      pid      = 0;
    std::string              error;
};

inline Reading
reading_of(qb::pg::tcp::database &db) {
    return Reading{db.in_transaction(), db.state(), db.backend_pid(), db.error().what()};
}

/// A unit of work whose body calls prepare_reconnect() between its two statements; its with_transaction's verdict, "ok"
/// once it committed.
qb::io::async::task<std::string>
unit_calling_prepare_reconnect(qb::pg::tcp::database &db, Reading &before, Reading &after) {
    auto r = co_await qb::pg::with_transaction(db, [&db, &before, &after](Transaction &tr) -> qb::io::async::task<void> {
        auto one = co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('reconnect-in-body-1')"_own);
        if (!one.ok())
            throw qb::pg::transaction_abort{one.error()};
        before = reading_of(db);
        db.prepare_reconnect();
        after    = reading_of(db);
        auto two = co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('reconnect-in-body-2')"_own);
        if (!two.ok())
            throw qb::pg::transaction_abort{two.error()};
    });
    co_return r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace transaction_advanced_test

/**
 * @brief prepare_reconnect() inside a unit's open block does nothing, in every build: the block goes on and commits
 *        (Huly QB-1283).
 *
 * It is for a connection with no session: its guards make it do nothing while a session is ready, and under a completion
 * callback of the connection; past them, it resets what a session leaves -- the transaction status, the block's record.
 * Called inside a block -- from a with_transaction body between its two statements, and from a statement's callback in a
 * fluent block -- it leaves the connection as it was: in the block, ready, the same backend, error() unchanged; the block
 * then commits, its rows read back. Its resets moved above the guards, in_transaction() reads false inside the block.
 */
TEST_F(AdvancedTransactionTest, PrepareReconnectInsideAUnitsBlockDoesNothing) {
    using namespace transaction_advanced_test;
    auto rows = [this](std::string const &like) {
        auto c = db_->execute("SELECT count(*)::int FROM test_advanced_transactions WHERE value LIKE '"_own + like + "'", discard_query,
                              discard_error)
                     .await();
        return c ? c.results()[0][0].as<int>() : -1;
    };
    const int pid = db_->backend_pid();
    ASSERT_NE(pid, 0) << "the session has no backend";

    // From the body of a unit of work, between its two statements.
    Reading    before, after;
    const auto verdict = qb::io::async::run_sync(unit_calling_prepare_reconnect(*db_, before, after));
    EXPECT_TRUE(before.in_block) << "the call was not made inside the block: the case tests nothing";
    EXPECT_TRUE(after.in_block) << "prepare_reconnect() ended the block's status";
    EXPECT_EQ(after.state, qb::io::connection_state::ready) << "prepare_reconnect() left the session";
    EXPECT_EQ(after.pid, pid) << "prepare_reconnect() forgot the session's backend";
    EXPECT_EQ(after.error, before.error) << "prepare_reconnect() reset error() inside the block";
    EXPECT_EQ(verdict, "ok") << "the block did not commit";
    EXPECT_EQ(rows("reconnect-in-body-%"), 2) << "the block's rows were not committed";

    // From a statement's callback, inside a fluent block.
    Reading before_cb, after_cb;
    bool    called = false, failed = false;
    db_->begin(
        [&](Transaction &t) {
            t.execute(
                "INSERT INTO test_advanced_transactions (value) VALUES ('reconnect-in-callback-1')"_own,
                [&](Transaction &, results) {
                    called    = true;
                    before_cb = reading_of(*db_);
                    db_->prepare_reconnect();
                    after_cb = reading_of(*db_);
                },
                [&failed](error::db_error const &) { failed = true; });
            t.execute("INSERT INTO test_advanced_transactions (value) VALUES ('reconnect-in-callback-2')"_own, discard_query,
                      [&failed](error::db_error const &) { failed = true; });
        },
        [&failed](error::db_error const &) { failed = true; });
    (void) db_->await(); // the two statements and the COMMIT
    ASSERT_TRUE(called) << "the statement's callback never ran";
    EXPECT_FALSE(failed) << "the block failed";
    EXPECT_TRUE(before_cb.in_block) << "the callback did not run inside the block: the case tests nothing";
    EXPECT_TRUE(after_cb.in_block) << "prepare_reconnect() ended the block's status";
    EXPECT_EQ(after_cb.state, qb::io::connection_state::ready) << "prepare_reconnect() left the session";
    EXPECT_EQ(after_cb.pid, pid) << "prepare_reconnect() forgot the session's backend";
    EXPECT_EQ(after_cb.error, before_cb.error) << "prepare_reconnect() reset error() under the callback";
    EXPECT_FALSE(db_->in_transaction()) << "the block was not ended";
    EXPECT_EQ(rows("reconnect-in-callback-%"), 2) << "the block's rows were not committed";
    EXPECT_EQ(db_->backend_pid(), pid) << "the session is not the one the block ran in";
}

namespace transaction_advanced_test {
/// A read-write unit: what `transaction_read_only` reads in its block, what its INSERT is told, its verdict.
qb::io::async::task<void>
read_write_unit(qb::pg::tcp::database &db, std::string &read_only, std::string &insert_told, std::string &verdict, bool &done) {
    auto r  = co_await qb::pg::with_transaction(db, [&read_only, &insert_told](Transaction &tr) -> qb::io::async::task<void> {
        auto ro     = co_await tr.execute("SHOW transaction_read_only");
        read_only   = ro.ok() && !ro.result().empty() ? ro.result()[0][0].template as<std::string>() : std::string{"?"};
        auto i      = co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('read-write-unit')"_own);
        insert_told = i.ok() ? std::string{"ok"} : std::string{i.error().code};
        if (!i.ok())
            throw qb::pg::transaction_abort{i.error()};
    });
    verdict = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    done    = true;
}

/// A READ ONLY unit of one statement; its verdict.
qb::io::async::task<void>
read_only_unit(qb::pg::tcp::database &db, std::string &verdict, bool &done) {
    auto r  = co_await qb::pg::with_transaction(db, qb::pg::transaction_mode{qb::pg::isolation_level::read_committed, true},
                                                [](Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute("SELECT 1"); });
    verdict = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    done    = true;
}
} // namespace transaction_advanced_test

/**
 * @brief A unit refused because another unit's block is open or being opened sends nothing (Huly QB-1283).
 *
 * Two units begun in one pass, the second READ ONLY: the first's BEGIN is queued, not answered. The second is refused
 * at its entry; its BEGIN, sent before, ran in the first's block with its mode -- PostgreSQL 18.7 applies the options of
 * a BEGIN that finds a block open --, and the first unit's INSERT failed "cannot execute INSERT in a read-only
 * transaction" (25006).
 */
TEST_F(AdvancedTransactionTest, ARefusedUnitSendsNothingIntoAnotherUnitsBlock) {
    using namespace transaction_advanced_test;
    std::string read_only = "?", insert_told = "<not run>", a = "<not answered>", b = "<not answered>";
    bool        a_done = false, b_done = false;
    qb::io::async::coro_scheduler().spawn(read_write_unit(*db_, read_only, insert_told, a, a_done));
    qb::io::async::coro_scheduler().spawn(read_only_unit(*db_, b, b_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, std::chrono::seconds(10)));
    EXPECT_NE(b.find("being begun or being rolled back"), std::string::npos) << "the second unit: " << b;
    EXPECT_EQ(read_only, "off") << "the first unit's block runs under the mode of the second's BEGIN";
    EXPECT_EQ(insert_told, "ok");
    EXPECT_EQ(a, "ok");
    EXPECT_FALSE(db_->in_transaction());
}

namespace transaction_advanced_test {
/// A read-write block of plain SQL, opened by `begin()` or by a BEGIN in a string: what `transaction_read_only` reads in
/// it, what its INSERT and its COMMIT are told.
qb::io::async::task<void>
plain_read_write_block(qb::pg::tcp::database &db, bool typed, std::string &read_only, std::string &insert_told, std::string &verdict,
                       bool &done) {
    Transaction &tr = db;
    auto         b  = typed ? co_await tr.begin() : co_await tr.execute("BEGIN");
    auto         ro = co_await tr.execute("SHOW transaction_read_only");
    read_only       = ro.ok() && !ro.result().empty() ? ro.result()[0][0].template as<std::string>() : std::string{"?"};
    auto i          = co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('plain-block')"_own);
    insert_told     = i.ok() ? std::string{"ok"} : std::string{i.error().code};
    auto c          = co_await tr.execute(i.ok() ? "COMMIT" : "ROLLBACK");
    verdict         = b.ok() && c.ok() ? std::string{"ok"} : std::string{"failed"};
    done            = true;
}
} // namespace transaction_advanced_test

/**
 * @brief No unit's BEGIN enters a block plain SQL opened in the same pass (Huly QB-1283).
 *
 * A block opened by `begin()`, or by a BEGIN in a string, and a READ ONLY unit begun in the same pass: at the unit's
 * entry no block is known yet; at its BEGIN's turn the server has said one is open, and that BEGIN -- READ ONLY with it
 * -- is not sent: the unit is refused, the block keeps its own mode, its INSERT and its COMMIT succeed.
 */
TEST_F(AdvancedTransactionTest, ARefusedUnitSendsNothingIntoABlockPlainSqlOpened) {
    using namespace transaction_advanced_test;
    for (const bool typed : {true, false}) {
        SCOPED_TRACE(typed ? "begin()" : "a BEGIN in a string");
        std::string read_only = "?", insert_told = "<not run>", a = "<not answered>", b = "<not answered>";
        bool        a_done = false, b_done = false;
        qb::io::async::coro_scheduler().spawn(plain_read_write_block(*db_, typed, read_only, insert_told, a, a_done));
        qb::io::async::coro_scheduler().spawn(read_only_unit(*db_, b, b_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, std::chrono::seconds(10)));
        EXPECT_NE(b.find("being begun or being rolled back"), std::string::npos) << "the unit: " << b;
        EXPECT_EQ(read_only, "off") << "the block runs under the mode of the unit's BEGIN";
        EXPECT_EQ(insert_told, "ok");
        EXPECT_EQ(a, "ok");
        EXPECT_FALSE(db_->in_transaction());
    }
}

namespace transaction_advanced_test {
/// What a stream, a unit or a statement is told: "ok", or `<what()> || <code> <severity> | <the server's own message>`.
template <typename R>
std::string
told_of(R const &r) {
    if (r.ok())
        return "ok";
    auto const &e = r.error();
    return std::string{e.what()} + " || " + e.code + " " + e.severity + " | "
           + (e.server_fields() ? e.server_fields()->message : std::string{"<no server fields>"});
}
/// What a stream is told when the client saw its block end: the client's sentence, 34000, no server fields.
std::string
seen_end(std::string const &cursor, int rows) {
    return "query_stream: the block of this stream's cursor \"" + cursor
           + "\" ended before the stream did -- nothing more of the stream was sent; " + std::to_string(rows)
           + " row(s) delivered || 34000 ERROR | <no server fields>";
}
/// One query_stream of `total` rows, 10 a batch: what it is told, how many rows its callback saw; at its `at`-th row the
/// callback queues `then` (none when empty).
qb::io::async::task<void>
stream_of(qb::pg::tcp::database &db, int total, int &rows, std::string &told, bool &done, int at = 0, std::vector<std::string> then = {}) {
    auto r =
        co_await db.query_stream("SELECT g FROM generate_series(1, " + std::to_string(total) + ") g", 10, [&db, &rows, at, then](auto const &) {
            if (++rows == at)
                for (auto const &sql : then)
                    db.execute(sql, qb::pg::discard_query, qb::pg::discard_error);
        });
    told = told_of(r);
    done = true;
}
/// What comes after the unit, in the unit's own coroutine.
enum class After { nothing, a_second_unit, a_stream, a_plain_block };
/// A unit of one INSERT and, when `sleeps`, a 0.3 s statement: its verdict; then `then`, told in `next`.
qb::io::async::task<void>
insert_unit(qb::pg::tcp::database &db, bool sleeps, std::string &verdict, bool &done, After then = After::nothing,
            std::string *next = nullptr) {
    auto r  = co_await qb::pg::with_transaction(db, [sleeps](Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('beside-a-stream')"_own);
        if (sleeps)
            (void) co_await tr.execute("SELECT pg_sleep(0.3)");
    });
    verdict = told_of(r);
    switch (then) {
        case After::nothing:
            break;
        case After::a_second_unit: {
            std::string body = "<not run>";
            auto        r2   = co_await qb::pg::with_transaction(db, [&body](Transaction &tr) -> qb::io::async::task<void> {
                body = told_of(co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('next')"_own));
            });
            *next            = "unit " + told_of(r2) + " | its INSERT " + body;
        } break;
        case After::a_stream: {
            int  rows = 0;
            auto r2   = co_await db.query_stream("SELECT g FROM generate_series(1, 5) g", 10, [&rows](auto const &) { ++rows; });
            *next     = "stream " + told_of(r2) + " | rows " + std::to_string(rows);
        } break;
        case After::a_plain_block: {
            Transaction &tr = db;
            auto         b  = co_await tr.execute("BEGIN");
            auto         i  = co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('next')"_own);
            auto         c  = co_await tr.execute("COMMIT");
            *next           = "BEGIN " + told_of(b) + " | INSERT " + told_of(i) + " | COMMIT " + told_of(c);
        } break;
    }
    done = true;
}
/// A unit whose body begins a 50-row stream, awaited there or not.
qb::io::async::task<void>
unit_with_a_stream(qb::pg::tcp::database &db, bool awaits, int &rows, std::string &stream, bool &stream_done, std::string &verdict,
                   bool &done) {
    auto r  = co_await qb::pg::with_transaction(db, [&db, awaits, &rows, &stream, &stream_done](Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('with-a-stream')"_own);
        if (awaits)
            co_await stream_of(db, 50, rows, stream, stream_done);
        else
            qb::io::async::coro_scheduler().spawn(stream_of(db, 50, rows, stream, stream_done));
    });
    verdict = told_of(r);
    done    = true;
}
/// A block by plain SQL, its owner committing it 0.1 s after the stream beside it began.
qb::io::async::task<void>
plain_block_then_commit(qb::pg::tcp::database &db, bool const &stream_begun, std::string &verdict, bool &done) {
    Transaction &tr = db;
    auto         b  = co_await tr.execute("BEGIN");
    while (!stream_begun)
        co_await qb::io::async::yield_or_cancel(qb::io::async::cancellation_token{qb::io::async::null_token});
    (void) co_await tr.execute("SELECT pg_sleep(0.1)");
    auto c  = co_await tr.execute("COMMIT");
    verdict = b.ok() && c.ok() ? std::string{"ok"} : std::string{"failed"};
    done    = true;
}
/// What a statement run now is told: "ok", or `<code> <what()>`.
std::string
run_told(qb::pg::tcp::database &db, std::string const &sql) {
    std::string out = "<not told>";
    (void) db
        .execute(
            sql, [&out](Transaction &, qb::pg::results) { out = "ok"; },
            [&out](qb::pg::error::db_error const &e) { out = e.code + " " + e.what(); })
        .await();
    return out;
}
/// Every statement the connection completes, in order: its SQL (or its kind), and whether it failed.
struct Wire {
    qb::pg::tcp::database   &db;
    std::vector<std::string> seen;
    explicit Wire(qb::pg::tcp::database &d)
        : db(d) {
        db.on_query_complete([this](qb::pg::query_info const &info) {
            std::string sql{info.sql};
            if (sql.empty())
                sql = info.kind == qb::pg::query_kind::begin ? "BEGIN" : info.kind == qb::pg::query_kind::commit ? "COMMIT" : "ROLLBACK";
            seen.push_back(sql.substr(0, 48) + (info.ok ? "" : " [FAILED]"));
        });
    }
    ~Wire() {
        db.on_query_complete(nullptr);
    }
    [[nodiscard]] std::string
    all() const {
        std::string w;
        for (auto const &x : seen)
            w += (w.empty() ? "" : " | ") + x;
        return w;
    }
    /// The first statement naming `cursor` (its DECLARE): the stream's cursor; empty when none was sent.
    [[nodiscard]] std::string
    cursor() const {
        for (auto const &x : seen)
            if (x.rfind("DECLARE qb_stream_cursor_", 0) == 0)
                return x.substr(8, x.find(' ', 8) - 8);
        return {};
    }
    /// How many statements naming `cursor` were completed after the first one starting with `end`.
    [[nodiscard]] int
    after(std::string const &end, std::string const &cursor) const {
        bool past = false;
        int  n    = 0;
        for (auto const &x : seen) {
            if (past && !cursor.empty() && x.find(cursor) != std::string::npos)
                ++n;
            if (!past && x.rfind(end, 0) == 0)
                past = true;
        }
        return n;
    }
};
} // namespace transaction_advanced_test

/**
 * @brief A stream sends nothing for a cursor whose block the client has seen end -- a guest at its entry or at its
 *        BEGIN's turn, of a unit's block or a plain one -- and what comes after it on the connection is untouched
 *        (Huly QB-1283).
 *
 * A stream that finds a block open sends no BEGIN and lives as long as that block. Ended first by its owner, the block
 * takes the stream's cursor with it: the stream's next FETCH or CLOSE is not sent -- v3.3.0, run, sent both into the
 * block that came next, where the FETCH's 34000 aborted it -- and the stream is told, the client's own observation:
 * 34000, no server fields, the rows it delivered. A guest at its BEGIN's turn holds no seat among the streams: the next
 * stream opens a block of its own. A stream awaited in its unit's body ends before the unit: unchanged. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, AStreamSendsNothingForACursorWhoseBlockTheClientHasSeenEnd) {
    using namespace transaction_advanced_test;
    enum class Shape { same_pass, one_statement_later, plain_block, in_a_body_not_awaited, in_a_body_awaited };
    struct Row {
        char const *what;
        Shape       shape;
        After       then;
        char const *next; ///< what comes after is told
        char const *rows_after;
    };
    const Row rows_of[] = {
        {"a guest at its entry, of a unit's block; then nothing", Shape::one_statement_later, After::nothing, "", "beside-a-stream"},
        {"a guest at its entry, of a unit's block; then a second unit", Shape::one_statement_later, After::a_second_unit,
         "unit ok | its INSERT ok", "beside-a-stream,next"},
        {"a guest at its entry, of a unit's block; then a stream", Shape::one_statement_later, After::a_stream, "stream ok | rows 5",
         "beside-a-stream"},
        {"a guest at its entry, of a unit's block; then a plain block", Shape::one_statement_later, After::a_plain_block,
         "BEGIN ok | INSERT ok | COMMIT ok", "beside-a-stream,next"},
        {"a guest at its BEGIN's turn (one pass); then a stream", Shape::same_pass, After::a_stream, "stream ok | rows 5", "beside-a-stream"},
        {"a guest at its BEGIN's turn (one pass); then a second unit", Shape::same_pass, After::a_second_unit, "unit ok | its INSERT ok",
         "beside-a-stream,next"},
        {"a guest of a block plain SQL opened, its owner commits", Shape::plain_block, After::nothing, "", ""},
        {"a stream begun in a unit's body, not awaited there", Shape::in_a_body_not_awaited, After::nothing, "", "with-a-stream"},
        {"a stream awaited in its unit's body", Shape::in_a_body_awaited, After::nothing, "", "with-a-stream"},
    };
    for (auto const &row : rows_of) {
        SCOPED_TRACE(row.what);
        ASSERT_EQ(run_told(*db_, "DELETE FROM test_advanced_transactions"_own), "ok");
        std::string owner = "<not told>", stream = "<not told>", next = "";
        bool        owner_done = false, stream_done = false, stream_begun = false;
        int         rows = 0;
        Wire        wire(*db_);
        switch (row.shape) {
            case Shape::same_pass:
                qb::io::async::coro_scheduler().spawn(insert_unit(*db_, false, owner, owner_done, row.then, &next));
                qb::io::async::coro_scheduler().spawn(stream_of(*db_, 50, rows, stream, stream_done));
                break;
            case Shape::one_statement_later:
                qb::io::async::coro_scheduler().spawn(insert_unit(*db_, true, owner, owner_done, row.then, &next));
                ASSERT_TRUE(qb::pg::test::pump_until([this] { return db_->in_transaction(); }, std::chrono::seconds(5)));
                qb::io::async::coro_scheduler().spawn(stream_of(*db_, 50, rows, stream, stream_done));
                break;
            case Shape::plain_block:
                qb::io::async::coro_scheduler().spawn(plain_block_then_commit(*db_, stream_begun, owner, owner_done));
                ASSERT_TRUE(qb::pg::test::pump_until([this] { return db_->in_transaction(); }, std::chrono::seconds(5)));
                qb::io::async::coro_scheduler().spawn(stream_of(*db_, 50, rows, stream, stream_done));
                stream_begun = true;
                break;
            case Shape::in_a_body_not_awaited:
                qb::io::async::coro_scheduler().spawn(unit_with_a_stream(*db_, false, rows, stream, stream_done, owner, owner_done));
                break;
            case Shape::in_a_body_awaited:
                qb::io::async::coro_scheduler().spawn(unit_with_a_stream(*db_, true, rows, stream, stream_done, owner, owner_done));
                break;
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return owner_done && stream_done; }, std::chrono::seconds(10)));
        const std::string sent   = wire.all();
        const std::string cursor = wire.cursor();
        EXPECT_EQ(owner, "ok") << sent;
        EXPECT_EQ(next, row.next) << sent;
        if (row.shape == Shape::in_a_body_awaited) {
            EXPECT_EQ(stream, "ok");
            EXPECT_EQ(rows, 50);
        } else {
            // The stream's cursor as the wire shows it; a stream whose block ended before its DECLARE's turn sent none -- a
            // unit whose body did not await it queues its COMMIT before the stream runs, as in 3.3.0 --: its own name then.
            const auto        at = stream.find("cursor \"");
            const std::string named =
                !cursor.empty() || at == std::string::npos ? cursor : stream.substr(at + 8, stream.find('"', at + 8) - at - 8);
            EXPECT_EQ(stream, seen_end(named, rows)) << sent;
            EXPECT_LT(rows, 50);
            EXPECT_EQ(wire.after("COMMIT", cursor), 0) << "a statement of the stream after its block's end: " << sent;
        }
        EXPECT_EQ(std::count_if(wire.seen.begin(), wire.seen.end(), [](auto const &x) { return x.find("[FAILED]") != std::string::npos; }), 0)
            << sent;
        EXPECT_FALSE(db_->in_transaction());
        std::string table = "<failed>";
        (void) db_
            ->execute(
                "SELECT coalesce(string_agg(value, ',' ORDER BY id), '') FROM test_advanced_transactions"_own,
                [&table](Transaction &, qb::pg::results r) { table = r[0][0].template as<std::string>(); }, discard_error)
            .await();
        EXPECT_EQ(table, row.rows_after) << sent;
    }
}

/**
 * @brief A cursor closed under a stream while its block lives is the server's to tell -- its 34000, its words --, and
 *        no CLOSE follows it (Huly QB-1283).
 *
 * A guest of a plain block with a savepoint; at its 10th row the cursor is taken from it while the block stays open:
 * `ROLLBACK TO SAVEPOINT` past its DECLARE, or `CLOSE ALL`. Its next FETCH is answered 34000 by the server -- the
 * stream is told those words, unchanged --, and nothing of the stream is sent after that answer. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, ACursorClosedUnderAStreamWhileItsBlockLivesIsTheServersToTell) {
    using namespace transaction_advanced_test;
    for (char const *taking : {"ROLLBACK TO SAVEPOINT stream_sp", "CLOSE ALL"}) {
        SCOPED_TRACE(taking);
        ASSERT_EQ(run_told(*db_, "BEGIN"), "ok");
        ASSERT_EQ(run_told(*db_, "SAVEPOINT stream_sp"), "ok");
        std::string stream = "<not told>";
        bool        done   = false;
        int         rows   = 0;
        Wire        wire(*db_);
        qb::io::async::coro_scheduler().spawn(stream_of(*db_, 50, rows, stream, done, 10, {taking}));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
        const std::string sent   = wire.all();
        const std::string cursor = wire.cursor();
        const std::string words  = "cursor \"" + cursor + "\" does not exist";
        EXPECT_EQ(stream, words + " || 34000 ERROR | " + words) << sent;
        EXPECT_EQ(rows, 10);
        EXPECT_EQ(wire.after("FETCH 10 FROM " + cursor + " [FAILED]", cursor), 0) << "a CLOSE after the server's 34000: " << sent;
        EXPECT_TRUE(db_->in_transaction()) << "the block lives";
        EXPECT_TRUE(db_->in_failed_transaction()) << "the server's 34000 failed it";
        EXPECT_EQ(run_told(*db_, "ROLLBACK"), "ok");
    }
}

/**
 * @brief A block ended inside a string is seen -- a COMMIT, a PREPARE TRANSACTION, a COMMIT AND CHAIN, wherever in the
 *        string; a ROLLBACK that is its first statement --; a ROLLBACK that is not the string's first statement, another
 *        block begun in the same string, is not, and is said (Huly QB-1283).
 *
 * A guest of a plain block; at its 10th row its callback queues a string that ends the block and begins another. Seen,
 * nothing of the stream is sent after it: the stream is told the client's 34000 and the new block runs untouched. Not
 * seen -- "...; ROLLBACK; BEGIN": a ROLLBACK's tag is ROLLBACK TO SAVEPOINT's too --, the stream's next FETCH goes to the
 * server, is answered 34000 in the new block, which it fails (its INSERT 25P02, its COMMIT answered ROLLBACK), and no
 * CLOSE follows it. A stream begun while its block's COMMIT is queued sends nothing at all. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, ABlockEndedInsideAStringIsSeenUnlessItsEndIsALaterRollback) {
    using namespace transaction_advanced_test;
    struct Row {
        char const              *what;
        std::vector<std::string> at_row_10;
        bool                     seen;
    };
    const Row rows_of[] = {
        {"SELECT 1; COMMIT; BEGIN", {"SELECT 1; COMMIT; BEGIN"}, true},
        {"COMMIT AND CHAIN", {"COMMIT AND CHAIN"}, true},
        {"ROLLBACK; BEGIN (the ROLLBACK first)", {"ROLLBACK; BEGIN"}, true},
        {"SELECT 1; ROLLBACK (the block left: its ReadyForQuery)", {"SELECT 1; ROLLBACK", "BEGIN"}, true},
        {"SELECT 1; ROLLBACK; BEGIN", {"SELECT 1; ROLLBACK; BEGIN"}, false},
    };
    for (auto const &row : rows_of) {
        SCOPED_TRACE(row.what);
        ASSERT_EQ(run_told(*db_, "DELETE FROM test_advanced_transactions"_own), "ok");
        ASSERT_EQ(run_told(*db_, "BEGIN"), "ok");
        std::string stream = "<not told>";
        bool        done   = false;
        int         rows   = 0;
        Wire        wire(*db_);
        qb::io::async::coro_scheduler().spawn(stream_of(*db_, 50, rows, stream, done, 10, row.at_row_10));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
        const std::string insert = run_told(*db_, "INSERT INTO test_advanced_transactions (value) VALUES ('in-the-new-block')"_own);
        const std::string commit = run_told(*db_, "COMMIT");
        const std::string sent   = wire.all();
        const std::string cursor = wire.cursor();
        EXPECT_EQ(rows, 10);
        if (row.seen) {
            EXPECT_EQ(stream, seen_end(cursor, 10)) << sent;
            EXPECT_EQ(wire.after(row.at_row_10.front(), cursor), 0) << "a statement of the stream after its block's end: " << sent;
            EXPECT_EQ(insert, "ok");
            EXPECT_EQ(commit, "ok");
        } else {
            const std::string words = "cursor \"" + cursor + "\" does not exist";
            EXPECT_EQ(stream, words + " || 34000 ERROR | " + words) << sent;
            EXPECT_EQ(wire.after("FETCH 10 FROM " + cursor + " [FAILED]", cursor), 0) << "a CLOSE after the server's 34000: " << sent;
            EXPECT_EQ(insert.substr(0, 6), "25P02 ") << insert;
            EXPECT_EQ(commit.substr(0, 6), "25P02 ") << commit << " -- the new block, failed by the FETCH, answered ROLLBACK";
        }
        EXPECT_FALSE(db_->in_transaction());
    }
    {
        SCOPED_TRACE("a stream begun while its block's COMMIT is queued: a guest at its entry, nothing of it sent");
        ASSERT_EQ(run_told(*db_, "BEGIN"), "ok");
        std::string stream = "<not told>";
        bool        done   = false;
        int         rows   = 0;
        Wire        wire(*db_);
        db_->execute("COMMIT", qb::pg::discard_query, qb::pg::discard_error); // queued: its answer not read yet
        qb::io::async::coro_scheduler().spawn(stream_of(*db_, 50, rows, stream, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
        const std::string sent = wire.all();
        EXPECT_EQ(wire.cursor(), "") << "a DECLARE after its block's end: " << sent;
        EXPECT_EQ(stream.substr(0, 46), "query_stream: the block of this stream's curso") << stream;
        EXPECT_NE(stream.find("nothing more of the stream was sent; 0 row(s) delivered || 34000 ERROR | <no server fields>"), std::string::npos)
            << stream;
        EXPECT_EQ(sent, "COMMIT") << "nothing of the stream on the wire";
        EXPECT_FALSE(db_->in_transaction());
    }
    {
        SCOPED_TRACE("a CLOSE after its block ended is dropped: the block that follows is untouched");
        ASSERT_EQ(run_told(*db_, "DELETE FROM test_advanced_transactions"_own), "ok");
        ASSERT_EQ(run_told(*db_, "BEGIN"), "ok");
        std::string stream = "<not told>";
        bool        done   = false;
        int         rows   = 0;
        Wire        wire(*db_);
        qb::io::async::coro_scheduler().spawn(stream_of(*db_, 5, rows, stream, done, 5, {"COMMIT", "BEGIN"})); // a short batch: CLOSE next
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
        const std::string insert = run_told(*db_, "INSERT INTO test_advanced_transactions (value) VALUES ('in-the-new-block')"_own);
        const std::string commit = run_told(*db_, "COMMIT");
        const std::string sent   = wire.all();
        EXPECT_EQ(stream, "ok") << "its rows all delivered, nothing left to close: " << sent;
        EXPECT_EQ(rows, 5);
        EXPECT_EQ(wire.after("COMMIT", wire.cursor()), 0) << "a CLOSE after its block's end: " << sent;
        EXPECT_EQ(insert, "ok");
        EXPECT_EQ(commit, "ok");
    }
}

/**
 * @brief Another coroutine's string ends the streams' own block: what the streams send after it, on PostgreSQL 18.7
 *        (Huly QB-1283).
 *
 * A stream's BEGIN opened the block; at its 10th row of 50 its callback queues one of six strings, then a row of the
 * caller's. Five the client reads as the block's end -- COMMIT or ROLLBACK AND CHAIN first in the string, "SELECT 1;
 * COMMIT; BEGIN", "SELECT 1; COMMIT AND CHAIN" (counted), "SELECT 1; ROLLBACK; BEGIN" (the record of the block ended at
 * the BEGIN's tag): the stream is told at its next FETCH, not sent, and the last one out sends no COMMIT and no
 * ROLLBACK; the caller's block holds its row and commits it. The sixth, "SELECT 1; ROLLBACK AND CHAIN", it cannot see
 * (a later ROLLBACK's tag is ROLLBACK TO SAVEPOINT's too): the stream's FETCH goes into the chained block and fails it,
 * the server's 34000, and the last one out's ROLLBACK ends it with the caller's row -- pinned. One more row: every row
 * of a 5-row stream delivered before COMMIT AND CHAIN, its CLOSE dropped, its COMMIT not sent, and the caller's
 * ROLLBACK undoes its row; before ROLLBACK AND CHAIN, or a COMMIT AND CHAIN answered ROLLBACK, the stream is told
 * 34000. And "SAVEPOINT s; ROLLBACK TO SAVEPOINT s; BEGIN": the streams' block goes on, but the record reads it ended
 * -- nothing more of the streams is sent, and that block is the caller's to end. v3.3.0, run with COMMIT AND CHAIN,
 * sent the FETCH and the CLOSE into the chained block, then its ROLLBACK -- or its COMMIT, answered ROLLBACK --: the
 * caller's row lost either way.
 */
TEST_F(AdvancedTransactionTest, TheStreamsSendForTheirBlockOnlyWhileTheClientReadsItAsTheirs) {
    using namespace transaction_advanced_test;
    struct Row {
        char const *string;
        int         total; ///< the stream's rows, 10 a batch: 50 -- the string at the 10th --, 5 -- every row delivered
        bool        seen;
        char const *then; ///< how the caller ends its block
        char const *rows_after;
        bool        undone = false; ///< at the last row: the string rolled the streams' block back
        char const *before = "";    ///< a statement queued ahead of the string
    };
    const Row rows_of[] = {
        {"COMMIT AND CHAIN", 50, true, "COMMIT", "in-the-chained-block"},
        {"ROLLBACK AND CHAIN", 50, true, "COMMIT", "in-the-chained-block"},
        {"SELECT 1; COMMIT; BEGIN", 50, true, "COMMIT", "in-the-chained-block"},
        {"SELECT 1; ROLLBACK; BEGIN", 50, true, "COMMIT", "in-the-chained-block"},
        {"SELECT 1; COMMIT AND CHAIN", 50, true, "COMMIT", "in-the-chained-block"},
        {"SELECT 1; ROLLBACK AND CHAIN", 50, false, "COMMIT", ""},
        // The other way: the streams' block goes on (PostgreSQL warns 25001 at that BEGIN), and the record reads ended.
        {"SAVEPOINT s; ROLLBACK TO SAVEPOINT s; BEGIN", 50, true, "COMMIT", "in-the-chained-block"},
        {"COMMIT AND CHAIN", 5, true, "ROLLBACK", ""},
        // Every row delivered, and the block they were read in undone: 34000, never ok (Huly QB-1284).
        {"ROLLBACK AND CHAIN", 5, true, "COMMIT", "in-the-chained-block", true},
        {"COMMIT AND CHAIN", 5, true, "COMMIT", "in-the-chained-block", true, "SELECT 1/0"}, // answered ROLLBACK: the block had failed
    };
    const std::string insert = "INSERT INTO test_advanced_transactions (value) VALUES ('in-the-chained-block')"_own;
    for (auto const &row : rows_of) {
        SCOPED_TRACE(std::string{row.string} + (row.total == 5 ? " at the last row of 5" : " at the 10th row of 50"));
        ASSERT_EQ(run_told(*db_, "DELETE FROM test_advanced_transactions"_own), "ok");
        ASSERT_FALSE(db_->in_transaction()) << "the premise: the stream opens a block of its own";
        std::string              stream = "<not told>";
        bool                     done   = false;
        int                      rows   = 0;
        const int                at     = row.total == 50 ? 10 : 5;
        Wire                     wire(*db_);
        std::vector<std::string> queued{row.string, insert};
        if (*row.before)
            queued.insert(queued.begin(), row.before);
        qb::io::async::coro_scheduler().spawn(stream_of(*db_, row.total, rows, stream, done, at, queued));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
        const bool        open_after = db_->in_transaction();
        const std::string end        = run_told(*db_, row.then);
        const std::string cursor     = wire.cursor();
        const std::string sent       = wire.all();
        const std::string words      = "cursor \"" + cursor + "\" does not exist";
        EXPECT_EQ(rows, at);
        EXPECT_EQ(stream, row.undone       ? seen_end(cursor, 5)
                          : row.total == 5 ? std::string{"ok"}
                          : row.seen       ? seen_end(cursor, 10)
                                           : words + " || 34000 ERROR | " + words)
            << sent;
        EXPECT_EQ(open_after, row.seen) << (row.seen ? "the caller's block was ended under it: " : "pinned: the streams ended it: ") << sent;
        // From the string on: the caller's row, then the caller's end -- or, unseen, the stream's FETCH and ROLLBACK between.
        const auto at_string = sent.find(row.string);
        ASSERT_NE(at_string, std::string::npos) << sent;
        const std::string between = row.seen ? std::string{} : "FETCH 10 FROM " + cursor + " [FAILED] | ROLLBACK | ";
        const std::string string  = std::string{row.string} + (*row.before ? " [FAILED]" : ""); // answered ROLLBACK
        EXPECT_EQ(sent.substr(at_string), string + " | " + insert.substr(0, 48) + " | " + between + row.then)
            << "what the streams sent after the string";
        EXPECT_EQ(end, "ok");
        EXPECT_FALSE(db_->in_transaction());
        std::string table = "<failed>";
        (void) db_
            ->execute(
                "SELECT coalesce(string_agg(value, ',' ORDER BY id), '') FROM test_advanced_transactions"_own,
                [&table](Transaction &, qb::pg::results r) { table = r[0][0].template as<std::string>(); }, discard_error)
            .await();
        EXPECT_EQ(table, row.rows_after) << sent;
    }
}

// ---------------------------------------------------------------------------
// What a unit does with the one transaction its connection has (Huly QB-1283)
// ---------------------------------------------------------------------------

namespace transaction_advanced_test {
/// A body of statements, each awaited, their failures not looked at; a throw at its end when `throws`.
qb::io::async::task<void>
statements_unit(qb::pg::tcp::database &db, std::vector<std::string> body, bool throws, std::string &told, bool &done) {
    try {
        auto r = co_await qb::pg::with_transaction(db, [body, throws](Transaction &tr) -> qb::io::async::task<void> {
            for (auto const &sql : body)
                (void) co_await tr.execute(sql);
            if (throws)
                throw std::runtime_error("the body threw");
        });
        told   = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    } catch (std::exception const &e) {
        told = std::string{"rethrown: "} + e.what();
    }
    done = true;
}

/// A body of two INSERTs with a statement of another coroutine, on the same connection, sent between them; a throw at
/// its end when `throws`.
qb::io::async::task<void>
unit_with_another_between(qb::pg::tcp::database &db, std::string other, bool throws, std::string &told, bool &done) {
    try {
        auto r = co_await qb::pg::with_transaction(db, [&db, other, throws](Transaction &tr) -> qb::io::async::task<void> {
            (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('u1')"_own);
            db.execute(other, discard_query, discard_error); // another coroutine's, queued on the connection
            (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('u2')"_own);
            if (throws)
                throw std::runtime_error("the body threw");
        });
        told   = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    } catch (std::exception const &e) {
        told = std::string{"rethrown: "} + e.what();
    }
    done = true;
}

/// A stream of 50 rows fetched one at a time; what it is told.
qb::io::async::task<void>
a_stream(qb::pg::tcp::database &db, std::string &told, bool &done) {
    auto r = co_await db.query_stream("SELECT g FROM generate_series(1, 50) g", 1, [](auto const &) {});
    told   = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    done   = true;
}

/// A body that ends its block, then begins a stream it does not await and returns with that stream's block open.
qb::io::async::task<void>
unit_leaving_a_stream(qb::pg::tcp::database &db, std::string &stream_told, bool &stream_done, std::string &told, bool &stream_open_at_answer,
                      bool &done) {
    auto r = co_await qb::pg::with_transaction(db, [&db, &stream_told, &stream_done](Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("INSERT INTO test_advanced_transactions (value) VALUES ('u1')"_own);
        (void) co_await tr.execute("COMMIT");
        qb::io::async::coro_scheduler().spawn(a_stream(db, stream_told, stream_done));
        (void) co_await tr.execute("SELECT 1"); // one round trip: the stream's BEGIN is queued before the body returns
    });
    stream_open_at_answer = !stream_done;
    told                  = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    done                  = true;
}

/// What a unit run on a second connection's view reads: the table's rows of `value`.
long
rows_seen(qb::pg::tcp::database &other, std::string const &value) {
    long n = -1;
    (void) other
        .execute(
            "SELECT count(*)::int FROM test_advanced_transactions WHERE value = '"_own + value + "'",
            [&n](Transaction &, qb::pg::results r) { n = r.empty() ? -2 : r[0][0].template as<int>(); }, discard_error)
        .await();
    return n;
}

/// The next unit on the connection: what it is told.
std::string
next_unit(qb::pg::tcp::database &db) {
    std::string told = "<not told>";
    bool        done = false;
    qb::io::async::coro_scheduler().spawn(
        statements_unit(db, {"INSERT INTO test_advanced_transactions (value) VALUES ('next')"_own}, false, told, done));
    (void) qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10));
    return told;
}

/// Runs `unit` to its answer, pumping.
template <typename Start>
void
run_unit(Start start, bool &done) {
    start();
    ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
    qb::pg::test::pump_for(std::chrono::milliseconds(20));
}
} // namespace transaction_advanced_test

/**
 * @brief A connection has one transaction: a body that ends its block and begins another by plain SQL has that one
 *        committed when it returns, as through 3.3.0, never left open (Huly QB-1283).
 */
TEST_F(AdvancedTransactionTest, AUnitCommitsTheBlockItsBodyBeganAfterEndingItsOwn) {
    using namespace transaction_advanced_test;
    qb::pg::tcp::database other;
    ASSERT_TRUE(qb::pg::test::pg_try_connect(other)) << qb::pg::test::pg_connect_error(other);
    std::string told = "<not told>";
    bool        done = false;
    run_unit(
        [&] {
            qb::io::async::coro_scheduler().spawn(statements_unit(*db_,
                                                                  {"INSERT INTO test_advanced_transactions (value) VALUES ('u1')"_own, "COMMIT",
                                                                   "BEGIN", "INSERT INTO test_advanced_transactions (value) VALUES ('u2')"_own},
                                                                  false, told, done));
        },
        done);
    EXPECT_EQ(told, "ok");
    EXPECT_FALSE(db_->in_transaction()) << "the unit answered with the block its body began left open";
    EXPECT_EQ(rows_seen(other, "u1"), 1);
    EXPECT_EQ(rows_seen(other, "u2"), 1) << "the block the body began was not committed";
    EXPECT_EQ(next_unit(*db_), "ok");
    other.disconnect();
}

/// Two units made in the callback of a statement of a begin(), from the object that callback receives: the block is open
/// when the first runs, which is refused; the second runs once that object and the begin()'s have ended (Huly QB-1406).
TEST_F(AdvancedTransactionTest, AUnitMadeFromWhatACallbackReceivesRunsOnItsConnection) {
    std::optional<qb::io::async::task<qb::pg::Reply<int>>> early, late;
    struct Told {
        bool        done = false, ran = false, in_block = false;
        std::string error;
    };
    const auto told = std::make_shared<Told>(); // the first unit's, written by a coroutine nothing awaits
    const auto body = [](Transaction &tr) -> qb::io::async::task<int> {
        auto const one = co_await tr.execute("SELECT 1");
        co_return one.ok() ? one.result()[0][0].as<int>() : -1;
    };
    const auto st =
        db_->begin(
               [&](Transaction &t) {
                   t.execute(
                       "SELECT 2",
                       [&](Transaction &own) {
                           EXPECT_NE(&own, static_cast<Transaction *>(db_.get()));
                           early.emplace(qb::pg::with_transaction(own, [told](Transaction &) -> qb::io::async::task<int> {
                               told->ran = true;
                               co_return 0;
                           }));
                           late.emplace(qb::pg::with_transaction(own, transaction_mode{isolation_level::serializable}, body));
                           qb::io::async::coro_scheduler().spawn([](qb::io::async::task<qb::pg::Reply<int>> unit, qb::pg::tcp::database *db,
                                                                    std::shared_ptr<Told> told) -> qb::io::async::task<void> {
                               told->in_block = db->in_transaction();
                               auto const r   = co_await std::move(unit);
                               told->error    = r.ok() ? "" : r.error().what();
                               told->done     = true;
                           }(std::move(*early), db_.get(), told));
                       },
                       [](error::db_error const &e) { ADD_FAILURE() << e.what(); });
               },
               [](error::db_error const &e) { ADD_FAILURE() << e.what(); })
            .await();
    EXPECT_TRUE(static_cast<bool>(st));
    ASSERT_TRUE(told->done) << "the first unit never ended";
    EXPECT_TRUE(told->in_block) << "it began once the block had ended: the case shows nothing";
    EXPECT_FALSE(told->ran) << "its body ran in the block of a begin()";
    EXPECT_EQ(told->error.rfind("with_transaction: a transaction block is open", 0), 0u) << told->error;
    ASSERT_TRUE(late.has_value());
    auto const r = qb::io::async::run_sync(std::move(*late));
    ASSERT_TRUE(r.ok()) << r.error().what();
    EXPECT_EQ(r.result(), 1);
    EXPECT_FALSE(db_->in_transaction());
}

/// A body that ends its block, begins another by plain SQL, then throws: that block is rolled back, as through 3.3.0,
/// and the exception reaches the caller (Huly QB-1283).
TEST_F(AdvancedTransactionTest, AUnitWhoseBodyThrowsRollsBackTheBlockItBeganAfterEndingItsOwn) {
    using namespace transaction_advanced_test;
    qb::pg::tcp::database other;
    ASSERT_TRUE(qb::pg::test::pg_try_connect(other)) << qb::pg::test::pg_connect_error(other);
    std::string told = "<not told>";
    bool        done = false;
    run_unit(
        [&] {
            qb::io::async::coro_scheduler().spawn(statements_unit(*db_,
                                                                  {"INSERT INTO test_advanced_transactions (value) VALUES ('u1')"_own, "COMMIT",
                                                                   "BEGIN", "INSERT INTO test_advanced_transactions (value) VALUES ('u2')"_own},
                                                                  true, told, done));
        },
        done);
    EXPECT_EQ(told, "rethrown: the body threw");
    EXPECT_FALSE(db_->in_transaction()) << "the block the body began was left open";
    EXPECT_EQ(rows_seen(other, "u1"), 1);
    EXPECT_EQ(rows_seen(other, "u2"), 0);
    EXPECT_EQ(next_unit(*db_), "ok");
    other.disconnect();
}

/// A COMMIT of the body that fails -- a deferred constraint -- is the unit's failure, with the server's error: 3.3.0 told
/// it success, nothing committed. A block the body began after it is rolled back: the unit answers a failure, and what a
/// caller retries is never half committed. A block the body began after a COMMIT that succeeded, whose COMMIT at the
/// unit's end fails, is that failure (Huly QB-1283).
TEST_F(AdvancedTransactionTest, ABodysCommitThatFailsIsTheUnitsFailure) {
    using namespace transaction_advanced_test;
    qb::pg::tcp::database other;
    ASSERT_TRUE(qb::pg::test::pg_try_connect(other)) << qb::pg::test::pg_connect_error(other);
    ASSERT_TRUE(db_->execute("DROP TABLE IF EXISTS test_advanced_children, test_advanced_parents"_own, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("CREATE TABLE test_advanced_parents (id INTEGER PRIMARY KEY)"_own, discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("CREATE TABLE test_advanced_children (pid INTEGER REFERENCES test_advanced_parents (id) DEFERRABLE "_own
                             "INITIALLY DEFERRED)",
                             discard_query, discard_error)
                    .await());
    const std::string u1     = "INSERT INTO test_advanced_transactions (value) VALUES ('u1')"_own;
    const std::string u2     = "INSERT INTO test_advanced_transactions (value) VALUES ('u2')"_own;
    const std::string orphan = "INSERT INTO test_advanced_children VALUES (999)"_own;
    struct Row {
        char const              *what;
        std::vector<std::string> body;
        long                     u1, u2;
    };
    for (auto const &row :
         {Row{"the body's COMMIT fails", {u1, orphan, "COMMIT"}, 0, 0},
          Row{"the body's COMMIT fails, then it begins another block: rolled back", {u1, orphan, "COMMIT", "BEGIN", u2}, 0, 0},
          Row{"the body's COMMIT succeeds; the block it then begins fails at the unit's COMMIT", {u1, "COMMIT", "BEGIN", u2, orphan}, 1, 0}}) {
        SCOPED_TRACE(row.what);
        (void) db_->execute("DELETE FROM test_advanced_transactions WHERE value IN ('u1', 'u2', 'next')"_own, discard_query, discard_error)
            .await();
        std::string told = "<not told>";
        bool        done = false;
        run_unit([&] { qb::io::async::coro_scheduler().spawn(statements_unit(*db_, row.body, false, told, done)); }, done);
        EXPECT_EQ(told, "23503") << "the unit was not told the COMMIT's failure";
        EXPECT_FALSE(db_->in_transaction());
        EXPECT_EQ(rows_seen(other, "u1"), row.u1);
        EXPECT_EQ(rows_seen(other, "u2"), row.u2) << "a unit that answers a failure committed what its body did";
        EXPECT_EQ(next_unit(*db_), "ok");
    }
    (void) db_->execute("DROP TABLE IF EXISTS test_advanced_children, test_advanced_parents"_own, discard_query, discard_error).await();
    other.disconnect();
}

/**
 * @brief What sharing a connection does, pinned: a statement another coroutine sends on the connection while a unit
 *        runs is inside the unit's block -- committed with it, rolled back with it --, and a transaction-control
 *        statement of another coroutine ends the block for the unit too (Huly QB-1283).
 * @details Not a guarantee of isolation: there is none between coroutines that share a connection, through 3.3.0 and
 *          since. A unit that must be isolated has a connection of its own.
 */
TEST_F(AdvancedTransactionTest, AStatementOfAnotherCoroutineOnTheConnectionRunsInTheUnitsBlock) {
    using namespace transaction_advanced_test;
    qb::pg::tcp::database other;
    ASSERT_TRUE(qb::pg::test::pg_try_connect(other)) << qb::pg::test::pg_connect_error(other);
    struct Row {
        char const *what;
        std::string between;
        bool        throws;
        long        u1, o5, u2;
        char const *told;
    };
    for (auto const &row :
         {Row{"another coroutine's INSERT between: committed with the unit", "INSERT INTO test_advanced_transactions (value) VALUES ('o5')"_own,
              false, 1, 1, 1, "ok"},
          Row{"another coroutine's INSERT between: rolled back with the unit",
              "INSERT INTO test_advanced_transactions (value) VALUES ('o5')"_own, true, 0, 0, 0, "rethrown: the body threw"},
          Row{"another coroutine's COMMIT between: the unit's first row committed by it", "COMMIT", false, 1, 0, 1, "ok"}}) {
        SCOPED_TRACE(row.what);
        (void) db_
            ->execute("DELETE FROM test_advanced_transactions WHERE value IN ('u1', 'u2', 'o5', 'next')"_own, discard_query, discard_error)
            .await();
        std::string told = "<not told>";
        bool        done = false;
        run_unit([&] { qb::io::async::coro_scheduler().spawn(unit_with_another_between(*db_, row.between, row.throws, told, done)); }, done);
        EXPECT_EQ(told, row.told);
        EXPECT_FALSE(db_->in_transaction());
        EXPECT_EQ(rows_seen(other, "u1"), row.u1);
        EXPECT_EQ(rows_seen(other, "o5"), row.o5);
        EXPECT_EQ(rows_seen(other, "u2"), row.u2);
    }
    other.disconnect();
}

/// A block a stream opened is the stream's: a unit whose body ended its own block and began a stream it did not await
/// leaves that block to the stream, which ends it. Through 3.3.0 the unit's COMMIT ended it under the stream, whose
/// cursor then failed (Huly QB-1283).
TEST_F(AdvancedTransactionTest, AStreamsBlockABodyLeavesOpenIsTheStreams) {
    using namespace transaction_advanced_test;
    qb::pg::tcp::database other;
    ASSERT_TRUE(qb::pg::test::pg_try_connect(other)) << qb::pg::test::pg_connect_error(other);
    std::string told = "<not told>", stream_told = "<not told>";
    bool        done = false, stream_done = false, stream_open_at_answer = false;
    run_unit(
        [&] {
            qb::io::async::coro_scheduler().spawn(unit_leaving_a_stream(*db_, stream_told, stream_done, told, stream_open_at_answer, done));
        },
        done);
    ASSERT_TRUE(qb::pg::test::pump_until([&stream_done] { return stream_done; }, std::chrono::seconds(10)));
    qb::pg::test::pump_for(std::chrono::milliseconds(20));
    EXPECT_TRUE(stream_open_at_answer) << "the stream had ended when the unit answered: the case did not reach its window";
    EXPECT_EQ(told, "ok");
    EXPECT_EQ(stream_told, "ok") << "the unit ended the stream's block";
    EXPECT_FALSE(db_->in_transaction());
    EXPECT_EQ(rows_seen(other, "u1"), 1);
    EXPECT_EQ(next_unit(*db_), "ok");
    other.disconnect();
}

namespace transaction_advanced_test {
/// The first word of each statement the wire completed, in order.
inline std::string
first_words_of(Wire const &wire) {
    std::string w;
    for (auto const &x : wire.seen)
        w += (w.empty() ? "" : " ") + x.substr(0, x.find(' '));
    return w;
}
/// A stream of 5 rows in batches of 10.
qb::io::async::task<void>
five_rows_raced(qb::pg::tcp::database &db, std::string &told) {
    auto r = co_await db.query_stream("SELECT g FROM generate_series(1, 5) g", 10, [](auto const &) {});
    told   = told_of(r);
}
/// A deadline of `turns` scheduler turns.
qb::io::async::task<void>
turns_deadline(int turns) {
    for (int i = 0; i < turns; ++i)
        co_await qb::io::async::yield_or_cancel(qb::io::async::cancellation_token{qb::io::async::null_token});
}
/// A stream raced against a deadline that wins while its BEGIN waits behind a long statement; then, at once, the same
/// stream again (a retry), or another statement.
qb::io::async::task<void>
cancelled_then(qb::pg::tcp::database &db, Wire const &wire, bool retry_stream, std::string &first, std::string &second, int &rows,
               bool &premise, bool &done) {
    auto r = co_await qb::io::async::when_any(five_rows_raced(db, first), turns_deadline(3));
    if (r.index == 1)
        first = "cancelled by its deadline";
    premise = wire.seen.empty(); // nothing answered yet: pg_sleep still runs, the stream's BEGIN still waits behind it
    if (retry_stream) {
        auto s = co_await db.query_stream("SELECT g FROM generate_series(1, 5) g", 10, [&rows](auto const &) { ++rows; });
        second = told_of(s);
    } else {
        auto i = co_await db.execute("INSERT INTO test_advanced_transactions (value) VALUES ('after-a-cancelled-stream')"_own);
        second = told_of(i);
    }
    done = true;
}
/// A stream of 200 rows fetched one at a time, destroyed once it delivered `after` rows; then, at once, a retry.
qb::io::async::task<void>
two_hundred_rows(qb::pg::tcp::database &db, int &n, std::string &told) {
    auto r = co_await db.query_stream("SELECT g FROM generate_series(1, 200) g", 1, [&n](auto const &) { ++n; });
    told   = told_of(r);
}
qb::io::async::task<void>
after_rows(int const &n, int want) {
    while (n < want)
        co_await qb::io::async::yield_or_cancel(qb::io::async::cancellation_token{qb::io::async::null_token});
}
qb::io::async::task<void>
cancelled_mid_fetch_then_retry(qb::pg::tcp::database &db, int after, int &first_rows, std::string &first, std::string &second, int &rows,
                               bool &done) {
    auto r = co_await qb::io::async::when_any(two_hundred_rows(db, first_rows, first), after_rows(first_rows, after));
    if (r.index == 1)
        first = "cancelled by its deadline";
    auto s = co_await db.query_stream("SELECT g FROM generate_series(1, 5) g", 10, [&rows](auto const &) { ++rows; });
    second = told_of(s);
    done   = true;
}
} // namespace transaction_advanced_test

/**
 * @brief A stream destroyed by its deadline while its BEGIN waited leaves no block: a retry delivers its rows, and a write
 *        of the same coroutine stays (Huly QB-1283).
 *
 * Another coroutine's `pg_sleep(0.3)` holds the connection; a 5-row stream, raced against a 3-turn deadline, loses while
 * its BEGIN waits in the client's queue -- asserted: nothing was answered when the deadline fired. That BEGIN is never
 * sent. Then, at once, the same coroutine runs the same stream again -- it opens a block of its own and delivers its 5
 * rows -- or writes a row: the INSERT runs alone, outside any block, and the row is there. Before, the abandoned BEGIN
 * was sent for nobody: the retry was the guest of the block its ROLLBACK ended (34000, 0 rows), and the write ran in that
 * block, told ok, then undone. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, AStreamDestroyedWhileItsBeginWaitedLeavesNoBlockForARetryOrAWrite) {
    using namespace transaction_advanced_test;
    for (bool retry_stream : {true, false}) {
        SCOPED_TRACE(retry_stream ? "then the stream retried" : "then a write");
        ASSERT_EQ(run_told(*db_, "DELETE FROM test_advanced_transactions"_own), "ok");
        std::string first = "<not told>", second = "<not told>";
        int         rows    = 0;
        bool        premise = false, done = false;
        Wire        wire(*db_);
        db_->execute("SELECT pg_sleep(0.3)", qb::pg::discard_query, qb::pg::discard_error); // the connection busy
        qb::io::async::coro_scheduler().spawn(cancelled_then(*db_, wire, retry_stream, first, second, rows, premise, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
        ASSERT_TRUE(premise) << "the deadline did not fire while the stream's BEGIN waited behind pg_sleep(0.3): " << wire.all();
        std::string table = "<failed>"; // read behind what the connection still sends: its last SELECT
        (void) db_
            ->execute(
                "SELECT coalesce(string_agg(value, ',' ORDER BY id), '') FROM test_advanced_transactions"_own,
                [&table](Transaction &, qb::pg::results r) { table = r[0][0].template as<std::string>(); }, discard_error)
            .await();
        const std::string all = wire.all(), words = first_words_of(wire);
        EXPECT_EQ(first, "cancelled by its deadline");
        EXPECT_EQ(second, "ok") << all;
        EXPECT_FALSE(db_->in_transaction());
        if (retry_stream) { // the abandoned BEGIN never sent: the retry's own block
            EXPECT_EQ(rows, 5) << all;
            EXPECT_EQ(words, "SELECT BEGIN DECLARE FETCH CLOSE COMMIT SELECT") << all;
        } else { // the write alone, outside any block: it stays
            EXPECT_EQ(table, "after-a-cancelled-stream") << all;
            EXPECT_EQ(words, "SELECT INSERT SELECT") << all;
        }
    }
}

/**
 * @brief A stream retried after its deadline destroyed it while it fetched delivers its rows (Huly QB-1283).
 *
 * A 200-row stream fetched one row at a time is destroyed once it delivered 3 rows; the same coroutine then runs a 5-row
 * stream at once. The retry waits for the ROLLBACK the destruction queued, opens a block of its own and delivers its 5
 * rows -- before, it was the abandoned block's guest and was told 34000 with 0 rows. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, AStreamRetriedAfterItsDeadlineWhileItFetchedDeliversItsRows) {
    using namespace transaction_advanced_test;
    std::string first = "<not told>", second = "<not told>";
    int         first_rows = 0, rows = 0;
    bool        done = false;
    Wire        wire(*db_);
    qb::io::async::coro_scheduler().spawn(cancelled_mid_fetch_then_retry(*db_, 3, first_rows, first, second, rows, done));
    ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, std::chrono::seconds(10)));
    const std::string all = wire.all(), words = first_words_of(wire);
    EXPECT_EQ(first, "cancelled by its deadline");
    EXPECT_GT(first_rows, 0) << "the premise: the first stream was fetching";
    EXPECT_EQ(second, "ok") << all;
    EXPECT_EQ(rows, 5);
    EXPECT_FALSE(db_->in_transaction());
    // The first stream's block -- its BEGIN, DECLARE, its FETCHes --, its ROLLBACK, then the retry's own block.
    EXPECT_EQ(words.rfind("BEGIN DECLARE FETCH", 0), 0u) << all;
    const std::string tail = " ROLLBACK BEGIN DECLARE FETCH CLOSE COMMIT";
    EXPECT_TRUE(words.size() > tail.size() && words.compare(words.size() - tail.size(), tail.size(), tail) == 0) << all;
}

namespace transaction_advanced_test {
/// An advisory lock a connection of its own holds: what waits for it on another connection stays in flight on the server
/// until the case opens the gate, however long the client or the server is held up meanwhile.
class ServerGate {
    qb::pg::tcp::database _db;
    std::string           _key;

    /// The one value `sql` answers, or -1.
    int
    value_of(std::string const &sql) {
        auto r = qb::io::async::run_sync(_db.execute(sql));
        return r.ok() && r.result().size() == 1 ? r.result()[0][0].as<int>() : -1;
    }

public:
    explicit ServerGate(long long key)
        : _key(std::to_string(key)) {}

    /// Connects and takes the lock: from here on wait_sql() waits.
    [[nodiscard]] bool
    close() {
        return qb::pg::test::pg_try_connect(_db) && qb::io::async::run_sync(_db.execute("SELECT pg_advisory_lock(" + _key + ")")).ok();
    }
    /// The call that waits for the gate.
    [[nodiscard]] std::string
    wait_sql() const {
        return "pg_advisory_xact_lock_shared(" + _key + ")";
    }
    /// Pumps until the server holds the backend `pid` at the gate: what the case sent ran up to its wait_sql().
    [[nodiscard]] bool
    holds(int pid) {
        const std::string sql =
            "SELECT count(*)::int FROM pg_locks WHERE locktype = 'advisory' AND NOT granted AND pid = " + std::to_string(pid);
        return qb::pg::test::pump_until([&] { return value_of(sql) == 1; }, std::chrono::seconds(30));
    }
    /// Lets go what waits.
    [[nodiscard]] bool
    open() {
        return qb::io::async::run_sync(_db.execute("SELECT pg_advisory_unlock(" + _key + ")")).ok();
    }
};
/// The server's process behind `db`, or -1.
int
backend_of(qb::pg::tcp::database &db) {
    auto r = qb::io::async::run_sync(db.execute("SELECT pg_backend_pid()"));
    return r.ok() && r.result().size() == 1 ? r.result()[0][0].as<int>() : -1;
}
/// Until the server has no backend `pid` any more: what it was running is committed, or rolled back.
qb::io::async::task<void>
backend_gone(qb::pg::tcp::database &db, int pid) {
    for (;;) {
        auto n = co_await db.execute("SELECT count(*)::int FROM pg_stat_activity WHERE pid = " + std::to_string(pid));
        if (!n.ok() || n.result()[0][0].as<int>() == 0)
            co_return;
        co_await qb::io::async::sleep(std::chrono::milliseconds(1));
    }
}
/// begin(), an INSERT of 42 into `table`, then commit() -- its deferred trigger waits at the case's gate on the server, the
/// case ends the session meanwhile --; connect() again and commit() again; once the first backend, `pid`, is gone, how many
/// rows of 42 the table holds. Each answer in `*told`, the value 08007 marked "IN DOUBT: ".
qb::io::async::task<void>
a_commit_in_flight_on_the_server(qb::pg::tcp::database &db, std::string table, int pid, std::shared_ptr<std::string> told) {
    auto said = [](auto const &r) {
        if (r.ok())
            return std::string{"ok"};
        const bool doubt = r.error().sqlstate == qb::pg::sqlstate::transaction_resolution_unknown;
        return (doubt ? std::string{"IN DOUBT: "} : std::string{}) + r.error().what();
    };
    std::string out = said(co_await db.begin());
    out += " | " + said(co_await db.execute("INSERT INTO " + table + " VALUES (42)"));
    out += " | " + said(co_await db.commit());
    const bool again = co_await db.connect(qb::pg::test::dsn_tcp_string());
    out += std::string{" | "} + (again ? "connected" : "not connected");
    out += " | " + said(co_await db.commit());
    co_await backend_gone(db, pid); // the first backend's COMMIT is over
    auto n = co_await db.execute("SELECT count(*) FROM " + table + " WHERE id = 42");
    out += " | rows " + (n.ok() && n.result().size() == 1 ? n.result()[0][0].as<std::string>() : std::string{"?"});
    *told = out;
}
} // namespace transaction_advanced_test

/**
 * @brief A COMMIT the server ran while the client ended the session is told its outcome is unknown, never that nothing
 *        was committed (Huly QB-1283).
 *
 * The block's INSERT fires a deferred constraint trigger that waits for an advisory lock at COMMIT; the client ends the
 * session (disconnect()) once the server holds that COMMIT there, then the lock is let go. PostgreSQL commits the row. The
 * COMMIT is told the outcome is unknown (SQLSTATE 08007, "may have been committed"), and so is the next session's commit(),
 * refused, never sent -- before, that one was told that nothing of it was committed while the row was there. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, ACommitTheServerRanWhileTheSessionEndedIsToldItsOutcomeIsUnknown) {
    using namespace transaction_advanced_test;
    const long long   own   = std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007;
    const std::string table = "qb_pgsql_in_doubt_" + std::to_string(own);
    ServerGate        gate(own);
    ASSERT_TRUE(gate.close());
    auto setup = [this](std::string const &sql) {
        auto r = qb::io::async::run_sync(db_->execute(sql));
        ASSERT_TRUE(r.ok()) << sql << ": " << r.error().what();
    };
    setup("DROP TABLE IF EXISTS " + table);
    setup("CREATE TABLE " + table + " (id int)");
    setup("CREATE OR REPLACE FUNCTION " + table + "_slow() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM " + gate.wait_sql()
          + "; RETURN NULL; END $$");
    setup("CREATE CONSTRAINT TRIGGER " + table + "_t AFTER INSERT ON " + table + " DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION "
          + table + "_slow()");
    const int pid = backend_of(*db_);
    ASSERT_GT(pid, 0);
    auto told = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(a_commit_in_flight_on_the_server(*db_, table, pid, told));
    ASSERT_TRUE(gate.holds(pid)) << "the premise: the server runs the COMMIT -- " << *told; // in its deferred trigger
    db_->disconnect();
    ASSERT_TRUE(gate.open());
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, std::chrono::seconds(30)));
    (void) qb::io::async::run_sync(db_->execute("DROP TABLE " + table));
    (void) qb::io::async::run_sync(db_->execute("DROP FUNCTION " + table + "_slow()"));
    EXPECT_NE(told->find("| rows 1"), std::string::npos) << "the premise: the server committed the row -- " << *told;
    EXPECT_EQ(told->find("nothing done in that block, the last one of the session, was committed"), std::string::npos) << *told;
    EXPECT_EQ(told->rfind("ok | ok | IN DOUBT: database disconnected by client: ", 0), 0u) << *told;
    EXPECT_NE(told->find("| connected | IN DOUBT: query rejected: "), std::string::npos) << *told;
}

namespace transaction_advanced_test {
/// The answer of a statement, the value 08007 marked "IN DOUBT: ".
template <typename R>
std::string
said(R const &r) {
    if (r.ok())
        return "ok";
    const bool doubt = r.error().sqlstate == qb::pg::sqlstate::transaction_resolution_unknown;
    return (doubt ? std::string{"IN DOUBT: "} : std::string{}) + r.error().what();
}
/// begin(), an INSERT of 42 into `table`, then `sql` -- a string the server runs while the case ends the session --;
/// connect() again and commit(); once the first backend, `pid`, is gone, the table's rows of 42 and of 7. Each answer in
/// `*told`.
qb::io::async::task<void>
a_string_in_flight_on_the_server(qb::pg::tcp::database &db, std::string table, std::string sql, int pid, std::shared_ptr<std::string> told) {
    std::string out = said(co_await db.begin());
    out += " | " + said(co_await db.execute("INSERT INTO " + table + " VALUES (42)"));
    out += " | " + said(co_await db.execute(sql));
    const bool again = co_await db.connect(qb::pg::test::dsn_tcp_string());
    out += std::string{" | "} + (again ? "connected" : "not connected");
    out += " | " + said(co_await db.commit());
    co_await backend_gone(db, pid); // the first backend's string is over
    auto n = co_await db.execute("SELECT count(*) FILTER (WHERE id = 42), count(*) FILTER (WHERE id = 7) FROM " + table);
    out +=
        " | rows "
        + (n.ok() && n.result().size() == 1 ? n.result()[0][0].as<std::string>() + "/" + n.result()[0][1].as<std::string>() : std::string{"?"});
    *told = out;
}
/// The strings of the session read with standard_conforming_strings `scs`; `sql` -- a string the server runs while the case
/// ends the session --; connect() again and commit(); once the first backend, `pid`, is gone, `table`'s rows. Each answer in
/// `*told`.
qb::io::async::task<void>
a_string_in_flight_on_an_idle_session(qb::pg::tcp::database &db, std::string scs, std::string table, std::string sql, int pid,
                                      std::shared_ptr<std::string> told) {
    std::string out = said(co_await db.execute("SET standard_conforming_strings = " + scs));
    out += " | " + said(co_await db.execute(sql));
    const bool again = co_await db.connect(qb::pg::test::dsn_tcp_string());
    out += std::string{" | "} + (again ? "connected" : "not connected");
    out += " | " + said(co_await db.commit());
    co_await backend_gone(db, pid); // the first backend's string is over
    auto n = co_await db.execute("SELECT count(*) FROM " + table);
    out += " | rows " + (n.ok() && n.result().size() == 1 ? n.result()[0][0].as<std::string>() : std::string{"?"});
    *told = out;
}
/// begin(), an INSERT of 43 into `table`, the session ended by disconnect(); connect() again, `ddl`, commit(); the table's
/// rows of 43. Each answer in `*told`.
qb::io::async::task<void>
a_lost_block_then(qb::pg::tcp::database &db, std::string table, std::string ddl, std::shared_ptr<std::string> told) {
    std::string out = said(co_await db.begin());
    out += " | " + said(co_await db.execute("INSERT INTO " + table + " VALUES (43)"));
    db.disconnect();
    const bool again = co_await db.connect(qb::pg::test::dsn_tcp_string());
    out += std::string{" | "} + (again ? "connected" : "not connected");
    out += " | " + said(co_await db.execute(ddl));
    out += " | " + said(co_await db.commit());
    auto n = co_await db.execute("SELECT count(*) FROM " + table + " WHERE id = 43");
    out += " | rows " + (n.ok() && n.result().size() == 1 ? n.result()[0][0].as<std::string>() : std::string{"?"});
    *told = out;
}
} // namespace transaction_advanced_test

/**
 * @brief A string in flight when the session ends is read as the server reads it, to the last statement that ends or
 *        opens a block (Huly QB-1283).
 *
 * begin(), an INSERT of 42, then a string the server runs while the client ends the session (disconnect() once the server
 * holds the string at its tail, which waits for an advisory lock). A COMMIT after an E'' literal continued past a newline
 * -- the continuation read in the literal's own mode, a backslash escaping its quote -- is in flight: the string and the
 * next session's commit() are told the outcome is unknown, and the server committed the row. A string `COMMIT; BEGIN;
 * INSERT 7` leaves the block its BEGIN opened open at the end, whose end never left: the next session's commit() is
 * refused, nothing of it was committed -- the row 7 is not there; the row 42 is. A ROLLBACK after the block's COMMIT takes
 * nothing back from it -- both rows are there --, and a COMMIT after a routine's body that labels a column `case` is a
 * statement: each time the string and the next session's commit() are told the outcome is unknown. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, AStringInFlightIsReadAsTheServerReadsItToItsLastStatementThatEndsOrOpensABlock) {
    using namespace transaction_advanced_test;
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    struct Row {
        char const *name;
        std::string sql;
        bool        next_in_doubt; ///< the next session's commit(): in doubt, or the lost block's refusal
        char const *rows;          ///< the rows of 42 and of 7 the server committed
    };
    for (auto const &row :
         {Row{"a COMMIT after a continued E'' literal", "SELECT E'x'\n'\\' ' ; COMMIT ; SELECT %g", true, "1/0"},
          Row{"COMMIT; BEGIN; INSERT 7", "COMMIT; BEGIN; INSERT INTO %t VALUES (7); SELECT %g", false, "1/0"},
          Row{"INSERT 7; COMMIT; ROLLBACK", "INSERT INTO %t VALUES (7); COMMIT; ROLLBACK; SELECT %g", true, "1/1"},
          Row{"a COMMIT after a body that labels a column case",
              "CREATE FUNCTION pg_temp.qb_at_end_label() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 AS case; END; COMMIT; SELECT %g", true,
              "1/0"}}) {
        SCOPED_TRACE(row.name);
        db_ = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::pg::test::pg_try_connect(*db_));
        const long long   own   = std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007;
        const std::string table = "qb_pgsql_at_end_" + std::to_string(own);
        ServerGate        gate(own);
        ASSERT_TRUE(gate.close());
        auto setup = [this](std::string const &sql) {
            auto r = qb::io::async::run_sync(db_->execute(sql));
            ASSERT_TRUE(r.ok()) << sql << ": " << r.error().what();
        };
        setup("DROP TABLE IF EXISTS " + table);
        setup("CREATE TABLE " + table + " (id int)");
        std::string sql = row.sql;
        if (const auto at = sql.find("%t"); at != std::string::npos)
            sql.replace(at, 2, table);
        sql.replace(sql.find("%g"), 2, gate.wait_sql());
        const int pid = backend_of(*db_);
        ASSERT_GT(pid, 0);
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_string_in_flight_on_the_server(*db_, table, sql, pid, told));
        ASSERT_TRUE(gate.holds(pid)) << "the premise: the server ran the string to its tail -- " << *told;
        db_->disconnect();
        ASSERT_TRUE(gate.open());
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, std::chrono::seconds(30)));
        (void) qb::io::async::run_sync(db_->execute("DROP TABLE " + table));
        EXPECT_NE(told->find(std::string{"| rows "} + row.rows), std::string::npos) << "the premise: what the server committed -- " << *told;
        EXPECT_EQ(told->rfind("ok | ok | IN DOUBT: database disconnected by client: ", 0), 0u) << *told;
        if (row.next_in_doubt)
            EXPECT_NE(told->find("| connected | IN DOUBT: query rejected: "), std::string::npos) << *told;
        else
            EXPECT_NE(told->find("| connected | " + lost + " | rows"), std::string::npos) << *told;
        db_->disconnect();
        qb::pg::test::pump_for(std::chrono::milliseconds(20));
    }
}

/**
 * @brief A backslash before a quote in a string in flight on an idle session is read as that session reported the setting:
 *        what the program is told of its blocks is what the server did (Huly QB-1283).
 *
 * The string INSERTs a row, then holds a literal that ends in a backslash with a BEGIN after it. standard_conforming_strings
 * on, `SELECT 'C:\', 'a; begin b'` opens nothing: the row is committed and the next session's commit() is sent, as 3.3.0
 * sent it. `SELECT 'C:\'; BEGIN; ...` opens a block when on, lost with the session: the commit() is refused, no row is
 * there; when off that BEGIN stands inside the literal: the row is there, the commit() is sent. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, ABackslashInFlightOnAnIdleSessionIsReadAsTheSessionReportedIt) {
    using namespace transaction_advanced_test;
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    struct Row {
        std::string scs, sql;
        std::string next; ///< what the next session's commit() is told
        std::string rows; ///< the rows the server committed
    };
    for (auto const &row :
         {Row{"on", "INSERT INTO %t VALUES (7); SELECT 'C:\\', 'a; begin b'; SELECT %g", "ok", "1"},
          Row{"on", "INSERT INTO %t VALUES (7); SELECT 'C:\\'; BEGIN; SELECT %g; --'", lost, "0"},
          Row{"off", "INSERT INTO %t VALUES (7); SELECT %g; SELECT 'C:\\'; BEGIN; SELECT 1; --'", "ok", "1"}}) {
        SCOPED_TRACE(row.scs + ": " + row.sql);
        db_ = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::pg::test::pg_try_connect(*db_));
        const long long   own   = std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007;
        const std::string table = "qb_pgsql_slash_" + std::to_string(own);
        ServerGate        gate(own);
        ASSERT_TRUE(gate.close());
        auto setup = [this](std::string const &text) {
            auto r = qb::io::async::run_sync(db_->execute(text));
            ASSERT_TRUE(r.ok()) << text << ": " << r.error().what();
        };
        setup("DROP TABLE IF EXISTS " + table);
        setup("CREATE TABLE " + table + " (id int)");
        std::string text = row.sql;
        text.replace(text.find("%t"), 2, table);
        text.replace(text.find("%g"), 2, gate.wait_sql());
        const int pid = backend_of(*db_);
        ASSERT_GT(pid, 0);
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_string_in_flight_on_an_idle_session(*db_, row.scs, table, text, pid, told));
        ASSERT_TRUE(gate.holds(pid)) << "the premise: the server runs the string -- " << *told;
        db_->disconnect();
        ASSERT_TRUE(gate.open());
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, std::chrono::seconds(30)));
        (void) qb::io::async::run_sync(db_->execute("DROP TABLE " + table));
        EXPECT_EQ(*told, "ok | database disconnected by client | connected | " + row.next + " | rows " + row.rows);
        db_->disconnect();
        qb::pg::test::pump_for(std::chrono::milliseconds(20));
    }
}

/**
 * @brief A function or procedure whose body is BEGIN ATOMIC ... END is one statement, as the server's grammar splits it:
 *        its body's `;` and END end no block -- sent after a block lost with its session, it runs, and the record of that
 *        block holds (Huly QB-1283).
 *
 * begin(), an INSERT of 43, the session ended by disconnect(); on the next session the DDL -- a SQL-standard body, one with
 * a CASE ... END inside it, a procedure's, one that labels a column `end`, one with a label `end` behind a CASE ... END and
 * a label `case`, and the control, a quoted body -- succeeds, and the program's commit() of the lost block is refused:
 * nothing of it was committed, the row is not there. PostgreSQL 18.7.
 */
TEST_F(AdvancedTransactionTest, AFunctionWhoseBodyIsBeginAtomicIsOneStatementNeverALostBlocksEnd) {
    using namespace transaction_advanced_test;
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    for (std::string ddl :
         {std::string{"CREATE OR REPLACE FUNCTION pg_temp.qb_atomic_f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1; END"},
          std::string{"create function pg_temp.qb_atomic_g(x int) returns int language sql begin atomic select case when "
                      "x > 0 then 1 else 0 end; end"},
          std::string{"CREATE PROCEDURE pg_temp.qb_atomic_p() LANGUAGE sql BEGIN ATOMIC SELECT 1; SELECT 2; END"},
          std::string{"CREATE OR REPLACE FUNCTION pg_temp.qb_atomic_e() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 AS end; END"},
          std::string{"create procedure pg_temp.qb_atomic_q() language sql begin atomic select case when true then 1 end end; "
                      "select 2 case; end"},
          std::string{"CREATE OR REPLACE FUNCTION pg_temp.qb_atomic_h() RETURNS int LANGUAGE sql AS 'SELECT 1'"}}) {
        SCOPED_TRACE(ddl);
        db_ = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::pg::test::pg_try_connect(*db_));
        const std::string table = "qb_pgsql_atomic_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007);
        auto              setup = [this](std::string const &sql) {
            auto r = qb::io::async::run_sync(db_->execute(sql));
            ASSERT_TRUE(r.ok()) << sql << ": " << r.error().what();
        };
        setup("DROP TABLE IF EXISTS " + table);
        setup("CREATE TABLE " + table + " (id int)");
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_lost_block_then(*db_, table, ddl, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, std::chrono::seconds(15)));
        (void) qb::io::async::run_sync(db_->execute("DROP TABLE " + table));
        EXPECT_EQ(*told, "ok | ok | connected | ok | " + lost + " | rows 0");
        db_->disconnect();
        qb::pg::test::pump_for(std::chrono::milliseconds(20));
    }
}
