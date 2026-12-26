/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file integration/resilience/coro-cancel-and-connection-loss.cpp
 * @brief The two things a live PostgreSQL connection can have done TO it from outside.
 *
 * Everything else in this suite drives the happy path plus client-initiated teardown. Two
 * shapes were untested against a live server, and both are shapes this codebase has been bitten
 * by before:
 *
 *   1. **A coroutine destroyed while parked on an in-flight query.** The destroy-while-parked
 *      class — ten sites in qb-io alone. The reply is already on its way when the frame goes
 *      away; the completion hook must observe that and drop it. `pg_awaiter` guards this with a
 *      `shared_ptr<bool> alive` cleared in its destructor.
 *
 *      The obvious oracle for that guard — "reading the dead frame is a use-after-free, ASan
 *      will say so" — is WRONG here, and measuring it was the whole design of this case. qb's
 *      coroutine frames come from a pooled freelist (`CoroutineFrameAllocator` /`BucketPool` in
 *      `coroutine/task.h`), so `h.destroy()` returns the block to the pool instead of to the
 *      allocator: the memory stays mapped, ASan never sees a free, and `schedule_resume`'s
 *      `handle.done()` on it reads a zeroed slot and quietly returns. Removing the guard is
 *      therefore INVISIBLE to a test that only destroys one coroutine — measured: it passes,
 *      clean, under ASan.
 *
 *      The pool is also what makes the guard load-bearing. It is LIFO, so the next spawn of the
 *      same size class gets that exact block back. An un-retracted completion then schedules a
 *      resume on an address that belongs to somebody else's coroutine, and resumes it out of
 *      turn. That is the hazard, and this case arms it deliberately: it recycles the frame
 *      under a second, innocent coroutine and requires that one to keep its own schedule.
 *      Negative control: delete `if (!s || !*s->alive) return;` from `pg_awaiter.h` and the
 *      recycled coroutine resumes while its own query is held on the server.
 *
 *   2. **A server-side drop mid-transaction.** Every "connection loss" case in this suite is a
 *      client-initiated `disconnect()`, which takes a synchronous path (`disconnect()` fails the
 *      queue itself) that never exercises `on(disconnected)`. A backend terminated from another
 *      session is the real thing: the socket dies under an in-flight query, inside an open
 *      transaction, with no cooperation from the client at all. `pg_terminate_backend()` from a
 *      second connection is exactly that, and it is deterministic — no sleeps, no port games.
 *      Negative control: delete the `fail_all_pending(...)` line from `on(disconnected)` and
 *      `ServerSideBackendTerminationFailsTheInFlightQuery` hangs on its watchdog instead of
 *      resuming.
 *
 * Tier: integration (REQUIRES live postgres, coroutine). Skip-not-fail via the shared fixture.
 *
 * @ingroup Pgsql
 */
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>

#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/test_config.hpp"
#include <qbm/pgsql/pgsql.h>

using namespace qb::pg;
using qb::pg::test::dsn_tcp_string;

namespace {

/// This run's own table: the CTest resource lock serializes the binaries of one run, and another run on the same server
/// would drop a table of a fixed name under this one.
const std::string kTable = "qb_pgsql_resilience_t_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007);

/**
 * @brief Pump the loop until @p pred or the watchdog expires; returns pred's final value.
 *
 * Bounded by wall clock only as a hang detector — never as a timing assumption.
 */
template <typename Pred>
bool
pump_until(Pred &&pred, std::chrono::milliseconds budget = std::chrono::milliseconds(15000)) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!pred()) {
        qb::io::async::run(EVRUN_NOWAIT);
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
    }
    return true;
}

/**
 * @brief A free coroutine (not a lambda) that parks on @p sql and records what came back.
 *
 * Deliberately NOT an immediately-invoked lambda: `task`'s `initial_suspend` is
 * `suspend_always`, so a `spawn(lambda(){...}())` closure is already destroyed by the time the
 * body runs (see qb/scripts/check-spawn-dangling-closure.py). Everything this needs is a
 * by-value parameter, and the pointers address fixture-owned flags. TearDown
 * destroys suspended frames before those flags and the database are released.
 */
qb::io::async::task<void>
park_on_query(qb::pg::tcp::database *db, std::string sql, bool *resumed, bool *reply_ok) {
    auto reply = co_await db->query(sql);
    // Only reached if the frame was NOT destroyed while parked.
    *reply_ok = reply.ok();
    *resumed  = true;
    co_return;
}

/// Integration fixture: connect-or-skip, then a clean work table.
class PgsqlResilienceTest : public qb::pg::test::PgIntegrationTest {
protected:
    bool orphan_resumed_  = false;
    bool orphan_reply_ok_ = false;
    bool heir_resumed_    = false;
    bool heir_reply_ok_   = false;
    bool resumed_         = false;
    bool reply_ok_        = true;

    void
    SetUp() override {
        qb::pg::test::PgIntegrationTest::SetUp(); // connect-or-skip
        if (IsSkipped() || HasFatalFailure())
            return;
        ASSERT_TRUE(
            db_->execute(std::string("DROP TABLE IF EXISTS ") + std::string(kTable), qb::pg::discard_query, qb::pg::discard_error).await());
        // NOT a TEMP table: the whole point of the connection-loss case is to read the row back
        // from a DIFFERENT session, and a TEMP table is invisible to one.
        ASSERT_TRUE(db_->execute(std::string("CREATE TABLE ") + std::string(kTable) + " (id INT PRIMARY KEY, v TEXT NOT NULL)",
                                 qb::pg::discard_query, qb::pg::discard_error)
                        .await());
    }

    void
    TearDown() override {
        if (db_) {
            db_->disconnect();
            qb::io::async::listener::current.reset_coro_scheduler();
            db_.reset();
        }
        if (IsSkipped() || HasFatalFailure()) // SetUp skipped or failed, or the body failed fatally: the next SetUp drops the table
            return;
        auto cleanup = std::make_unique<qb::pg::tcp::database>(); // the table outlives its session: a fresh one drops it
        if (qb::pg::test::pg_try_connect(*cleanup)) {
            (void) cleanup->execute("DROP TABLE IF EXISTS " + std::string(kTable), qb::pg::discard_query, qb::pg::discard_error).await();
            cleanup->disconnect();
        }
    }
};

} // namespace

// ------------------------------------------------------------------------------------------
// 1. Coroutine destroyed mid-flight
// ------------------------------------------------------------------------------------------

/**
 * @brief A destroyed coroutine's late reply must not resume whoever inherited its frame.
 *
 * Each query waits on the live server for an advisory lock that a second session holds, so the case decides when each reply
 * comes, however long the client or the server is held up:
 *
 *   - the first query is seen waiting for its lock, its coroutine parked inside `pg_awaiter::await_suspend`;
 *     `cancel_spawned()` destroys that frame and `~pg_awaiter` retracts the shared `alive` flag. The block goes back to the
 *     coroutine frame pool;
 *   - a second coroutine is spawned -- same coroutine function, therefore the same frame size class, therefore (LIFO
 *     freelist) the same block. It parks on the second query, which the client sends once the first is answered;
 *   - the first lock is let go: the ORPHANED reply arrives. The completion hook must drop it. If it does not, it schedules a
 *     resume on its remembered handle -- now the second coroutine -- and that coroutine wakes with a `Reply` that was never
 *     its own;
 *   - the second query is seen waiting for its lock: the orphaned reply has been read, and the second coroutine must still be
 *     parked;
 *   - the second lock is let go: it resumes on its own reply, successfully, on a connection that is still in sync.
 *
 * The frame-identity check is an instrument check, not decoration: if the pool did not hand the
 * block back, the recycled-frame hazard is not armed and the "still parked" assertion below proves nothing.
 * It reports that rather than passing quietly.
 */
TEST_F(PgsqlResilienceTest, CoroutineDestroyedWhileParkedOnLiveQuery) {
    const long long own  = std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007;
    const auto      lock = [own](int which) {
        return std::to_string(own + which);
    };
    const auto waits = [&lock](int which) {
        return "SELECT pg_advisory_xact_lock_shared(" + lock(which) + ")";
    };
    auto probe = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::pg::test::pg_try_connect(*probe));
    for (int which : {0, 1})
        ASSERT_TRUE(qb::io::async::run_sync(probe->query("SELECT pg_advisory_lock(" + lock(which) + ")")).ok());

    auto orphan = qb::io::async::coro_scheduler().spawn_tracked(park_on_query(db_.get(), waits(0), &orphan_resumed_, &orphan_reply_ok_));
    ASSERT_TRUE(orphan) << "spawn_tracked returned an empty handle — nothing was parked";
    void *const orphan_frame = orphan.address();

    // Wait for the server itself to hold the backend at the lock. Positive evidence that the
    // coroutine is parked on real in-flight work, rather than a sleep-and-hope.
    const int target = db_->backend_pid();
    ASSERT_GT(target, 0);
    const auto held_at = [&](int which) {
        return pump_until(
            [&] {
                auto r =
                    qb::io::async::run_sync(probe->query("SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted AND pid = "
                                                         + std::to_string(target) + " AND objid = " + lock(which)));
                return r.ok() && r.result().size() == 1 && r.result()[0][0].as<std::int64_t>() == 1;
            },
            std::chrono::seconds(30));
    };
    ASSERT_TRUE(held_at(0)) << "the query never ran on the backend; the coroutine was not parked on real work";

    // Destroy the parked frame; ~pg_awaiter retracts the alive flag and the block is pooled.
    qb::io::async::coro_scheduler().cancel_spawned(orphan);

    // Recycle it under an innocent coroutine.
    auto heir = qb::io::async::coro_scheduler().spawn_tracked(park_on_query(db_.get(), waits(1), &heir_resumed_, &heir_reply_ok_));
    ASSERT_TRUE(heir);
    EXPECT_EQ(heir.address(), orphan_frame)
        << "the coroutine frame pool did not hand the cancelled frame back to the next spawn, so the recycled-frame hazard is NOT "
           "armed and the early-resume check below cannot observe it";

    // Let the orphaned reply come. The next query leaves once that reply has been read: the server holds it at its own lock.
    ASSERT_TRUE(qb::io::async::run_sync(probe->query("SELECT pg_advisory_unlock(" + lock(0) + ")")).ok());
    ASSERT_TRUE(held_at(1)) << "the surviving coroutine's query never ran: swallowing the orphaned reply desynced the protocol stream";

    EXPECT_FALSE(orphan_resumed_) << "the destroyed coroutine was resumed";
    EXPECT_FALSE(heir_resumed_) << "a reply belonging to a coroutine that no longer exists resumed the coroutine that inherited its "
                                   "frame — while its own query is still held on the server";

    // The heir must still get its own, correct completion, on a connection still in sync.
    ASSERT_TRUE(qb::io::async::run_sync(probe->query("SELECT pg_advisory_unlock(" + lock(1) + ")")).ok());
    ASSERT_TRUE(pump_until([&] { return heir_resumed_; }, std::chrono::milliseconds(30000)))
        << "the surviving coroutine never resumed: swallowing the orphaned reply desynced the protocol stream";
    EXPECT_TRUE(heir_reply_ok_) << "the surviving coroutine resumed with a failure";
    EXPECT_FALSE(orphan_resumed_);

    EXPECT_TRUE(db_->is_connected()) << "swallowing the orphaned reply took the connection down with it";
    EXPECT_EQ(db_->backend_pid(), target) << "the client silently reconnected instead of keeping the session";
    auto after = qb::io::async::run_sync(db_->query("SELECT 42 AS answer"));
    ASSERT_TRUE(after.ok()) << "connection unusable after the orphaned reply: " << after.error().what();
    ASSERT_EQ(after.result().size(), 1u);
    EXPECT_EQ(after.result()[0][0].as<int>(), 42) << "protocol stream desynced: the orphaned reply was not consumed cleanly";

    probe->disconnect();
}

// ------------------------------------------------------------------------------------------
// 2. Server-side drop mid-transaction
// ------------------------------------------------------------------------------------------

/**
 * @brief A backend killed from another session must fail the in-flight query and roll the
 *        transaction back.
 *
 * Sequence, all on a real server: BEGIN, INSERT (uncommitted), then park a coroutine on
 * `pg_sleep(30)` — long enough that nothing can complete by accident. From a second connection,
 * `pg_terminate_backend()` the first one. The socket dies under the in-flight query with no
 * client cooperation whatsoever, which is the path `on(disconnected)` exists for and which
 * `disconnect()` (synchronous, client-initiated) never takes.
 *
 * What the consumer must observe:
 *   - the parked `co_await` RESUMES, with a failed reply — a hang here is the actual hazard,
 *     since the caller has no other way to learn the socket is gone;
 *   - `is_connected()` goes false, so the next `query()` fails fast instead of enqueuing work
 *     that can never be sent;
 *   - the uncommitted INSERT is not visible from any other session: the server rolled the
 *     transaction back when it killed the backend. Asserted from a third connection, because a
 *     dirty read of one's own aborted transaction would prove nothing.
 */
TEST_F(PgsqlResilienceTest, ServerSideBackendTerminationFailsTheInFlightQuery) {
    const int target = db_->backend_pid();
    ASSERT_GT(target, 0);

    // Open a transaction and write a row that must NEVER become visible.
    ASSERT_TRUE(qb::io::async::run_sync(db_->query("BEGIN")).ok());
    auto ins = qb::io::async::run_sync(db_->query(std::string("INSERT INTO ") + std::string(kTable) + " (id, v) VALUES (1, 'doomed')"));
    ASSERT_TRUE(ins.ok()) << ins.error().what();

    // Park on a query that cannot finish on its own.
    auto handle = qb::io::async::coro_scheduler().spawn_tracked(park_on_query(db_.get(), "SELECT pg_sleep(30)", &resumed_, &reply_ok_));
    ASSERT_TRUE(handle);

    auto killer = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::pg::test::pg_try_connect(*killer));
    ASSERT_NE(killer->backend_pid(), target) << "the killer must be a different backend";

    // Wait until the sleep is genuinely running on the target backend, then kill it.
    ASSERT_TRUE(pump_until([&] {
        auto r = qb::io::async::run_sync(
            killer->query("SELECT count(*) FROM pg_stat_activity WHERE pid = " + std::to_string(target) + " AND state = 'active'"));
        return r.ok() && r.result().size() == 1 && r.result()[0][0].as<std::int64_t>() == 1;
    })) << "pg_sleep never became active on the target backend";

    auto killed = qb::io::async::run_sync(killer->query("SELECT pg_terminate_backend(" + std::to_string(target) + ")"));
    ASSERT_TRUE(killed.ok()) << killed.error().what();

    // The awaiting coroutine must be woken by the disconnect, not left parked forever.
    ASSERT_TRUE(pump_until([&] { return resumed_; })) << "the coroutine parked on the killed connection never resumed: a caller has no "
                                                         "other way to learn the socket is gone, so this is an unbounded hang";
    EXPECT_FALSE(reply_ok_) << "the query on a terminated backend reported success";

    // `pg_terminate_backend` sends an ErrorResponse (57P01) and THEN closes the socket, so the
    // failed reply above arrives one or more loop turns BEFORE the FIN. Pump for the close
    // rather than assuming it landed with the error, and bound it: never observing it is the
    // defect (a handle that still reports connected accepts queries onto a dead socket, whose
    // awaiters can then never be resolved).
    ASSERT_TRUE(pump_until([&] { return !db_->is_connected(); }))
        << "the handle still reports connected after the server dropped it; queries submitted now are enqueued on a dead socket and "
           "their awaiters hang forever";

    // Fail fast, not hang, on the next use of the dead handle.
    auto after = qb::io::async::run_sync(db_->query("SELECT 1"));
    EXPECT_FALSE(after.ok()) << "a query on a handle whose backend was terminated reported success";

    // The uncommitted row must be gone, seen from a session that never touched it.
    auto witness = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::pg::test::pg_try_connect(*witness));
    auto seen = qb::io::async::run_sync(witness->query(std::string("SELECT count(*) FROM ") + std::string(kTable) + " WHERE id = 1"));
    ASSERT_TRUE(seen.ok()) << seen.error().what();
    ASSERT_EQ(seen.result().size(), 1u);
    EXPECT_EQ(seen.result()[0][0].as<std::int64_t>(), std::int64_t{0}) << "the transaction open on the terminated backend left a visible row";

    witness->disconnect();
    killer->disconnect();
}
