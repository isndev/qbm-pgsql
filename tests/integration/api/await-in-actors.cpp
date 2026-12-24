/**
 * @file await-in-actors.cpp
 * @brief Which await() reports a statement refused inside the program's own call, when that program is an actor.
 *
 * A statement refused inside `execute()`, before anything of it left, is owed to the `await()` chained on that call, in
 * the same run of the program's code: the same event handler, tick callback, deferred call or coroutine step. Every
 * other `await()` reports only what it covers (Huly QB-1283). Here the program is one or two actors on one core: the
 * refusal in one run, the `await()` in another, for every pair of runs a core puts one behind the other.
 *
 * Each case says what makes its premise true: the refused statement's callback was told inside the call and queued a
 * `SELECT 1`, the `await()` was entered with that statement queued, and -- where the case is about it -- the loop counted
 * no event between the two. The verdicts are read once the engine is joined, never on the core's thread.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <gtest/gtest.h>
#include <qb/actor.h>
#include <qb/core/patterns.h>
#include <qb/icallback.h>
#include <qb/io/async.h>
#include <qb/main.h>
#include <qbm/pgsql/pgsql.h>

#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/pg_pump.hpp"
#include "../../shared/test_config.hpp"

using namespace std::chrono_literals;

namespace await_in_actors_test {

/// What one run of the program saw: written on the core's thread, read once the engine is joined.
struct seen {
    int         refused  = 0;            ///< times the refused statement's callback was told
    bool        returned = false;        ///< that execute() has returned
    bool        in_call  = false;        ///< it was told before that
    std::string told;                    ///< what it was told
    int         answered   = 0;          ///< rows of the statements the program had queued behind the refusal
    std::size_t refused_at = 0;          ///< the loop's count of events when the refused call returned
    std::size_t awaited_at = 0;          ///< the same count when the await() was entered
    bool        awaited    = false;      ///< the await() returned
    bool        ok         = false;      ///< its status
    std::string error;                   ///< its status' error, when it failed
    bool        same_run_premise = true; ///< what else the case needs to be the one it names
};

/// The loop's count of events, on the thread that runs this.
inline std::size_t
loop_events() {
    return qb::io::async::listener::current.total_events_processed();
}

/// A prepared statement nobody registered: refused inside this call. Its error callback queues `SELECT 1` behind it.
inline qb::pg::detail::Transaction &
refused_call(qb::pg::tcp::database &db, seen &out) {
    auto &call =
        db.execute("await_in_actors_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&db, &out](qb::pg::error::db_error const &e) {
            ++out.refused;
            out.in_call = !out.returned;
            out.told    = e.what();
            db.execute("SELECT 1", [&out](qb::pg::detail::Transaction &, qb::pg::resultset) { ++out.answered; }, qb::pg::discard_error);
        });
    out.returned   = true;
    out.refused_at = loop_events();
    return call;
}

/// Notes what an await() reported.
inline void
note(seen &out, qb::pg::detail::Transaction::status &&st) {
    out.awaited = true;
    out.ok      = static_cast<bool>(st);
    if (!st)
        out.error = st.error().what();
}

/// A bare await(), chained on no call: it covers what is queued on the connection.
inline void
bare_await(qb::pg::tcp::database &db, seen &out) {
    out.awaited_at = loop_events();
    note(out, db.await());
}

struct First : qb::Event {};
struct Second : qb::Event {};

/// An actor with a connection of its own, made on its core.
class connected : public qb::Actor {
protected:
    qb::pg::tcp::database _db;
    seen                 *_out; // the engine copies an actor's arguments: a pointer stays the test's

    explicit connected(seen *out)
        : _out(out) {}

    /// The program is over: the engine stops.
    void
    over() {
        _db.disconnect();
        broadcast<qb::KillEvent>();
    }
};

/// Two handlers one core pass runs one behind the other.
class two_handlers final : public connected {
public:
    enum class shape { bare, own, chained };

    two_handlers(seen *out, shape s)
        : connected(out)
        , _shape(s) {}

    qb::io::async::task<bool>
    onInit() override {
        registerEvent<First>(*this);
        registerEvent<Second>(*this);
        if (!co_await _db.connect(qb::pg::test::dsn_tcp_string()))
            co_return false;
        push<First>(id()); // both delivered, in this order, by the core's next receive
        push<Second>(id());
        co_return true;
    }

    void
    on(First const &) {
        if (_shape == shape::chained)
            note(*_out, refused_call(_db, *_out).await());
        else
            (void) refused_call(_db, *_out);
    }

    void
    on(Second const &) {
        if (_shape == shape::bare)
            bare_await(_db, *_out);
        else if (_shape == shape::own) {
            _out->awaited_at = loop_events();
            note(*_out, _db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error).await());
        }
        over();
    }

private:
    shape const _shape;
};

/// A tick callback and an event handler, one behind the other: the tick first (its event is handled by the next pass),
/// or the handler first (the tick of its own pass comes after it).
class tick_and_handler final
    : public connected
    , public qb::ICallback {
public:
    enum class order { tick_then_handler, handler_then_tick };

    tick_and_handler(seen *out, order o)
        : connected(out)
        , _order(o) {}

    qb::io::async::task<bool>
    onInit() override {
        registerEvent<First>(*this);
        if (!co_await _db.connect(qb::pg::test::dsn_tcp_string()))
            co_return false;
        registerCallback(*this);
        if (_order == order::handler_then_tick)
            push<First>(id());
        co_return true;
    }

    void
    on(qb::LoopEvent const &) override {
        if (_step == 0 && _order == order::tick_then_handler) {
            (void) refused_call(_db, *_out);
            push<First>(id());
            _step = 1;
        } else if (_step == 1 && _order == order::handler_then_tick) {
            bare_await(_db, *_out);
            _step = 2;
            over();
        } else if (_step == 1)
            _out->same_run_premise = false; // a whole pass went by before the handler
    }

    void
    on(First const &) {
        if (_order == order::handler_then_tick)
            (void) refused_call(_db, *_out);
        else {
            bare_await(_db, *_out);
            over();
        }
        ++_step;
    }

private:
    order const _order;
    int         _step = 0;
};

/// Two events that reach the actor while it is activating: the core keeps them and replays both, one behind the other,
/// once its onInit() is over.
class replayed final : public connected {
public:
    explicit replayed(seen *out)
        : connected(out) {}

    qb::io::async::task<bool>
    onInit() override {
        registerEvent<First>(*this);
        registerEvent<Second>(*this);
        if (!co_await _db.connect(qb::pg::test::dsn_tcp_string()))
            co_return false;
        push<First>(id());
        push<Second>(id());
        co_await context().sleep(1ms); // the pass that delivers them finds the actor activating
        _init_over = true;
        co_return true;
    }

    void
    on(First const &) {
        _out->same_run_premise = _init_over; // delivered in that earlier pass, handled now: replayed
        (void) refused_call(_db, *_out);
    }

    void
    on(Second const &) {
        bare_await(_db, *_out);
        over();
    }

private:
    bool _init_over = false;
};

/// What two actors of one core share: the connection of one of them, and who ticks first in a pass.
struct shared_connection {
    qb::pg::tcp::database *db = nullptr;
    seen                   out;
    std::uint64_t          first_in = 0; ///< the pass whose first tick was `leader`'s
    qb::ActorId            leader;
    bool                   led        = false; ///< the order of the two ticks is known: `leader`'s first
    std::uint64_t          refused_in = 0;     ///< the pass of the refusal
    bool                   done       = false;
};

/// One of two actors whose tick callbacks use one connection object: the first of a pass is refused, the other one waits.
class sharing final
    : public connected
    , public qb::ICallback {
public:
    sharing(shared_connection *shared, bool owner)
        : connected(&shared->out)
        , _shared(shared)
        , _owner(owner) {}

    qb::io::async::task<bool>
    onInit() override {
        if (_owner) {
            if (!co_await _db.connect(qb::pg::test::dsn_tcp_string()))
                co_return false;
            _shared->db = &_db;
        }
        registerCallback(*this);
        co_return true;
    }

    void
    on(qb::LoopEvent const &pass) override {
        if (_shared->db == nullptr || _shared->done)
            return;
        if (!_shared->led) {
            if (_shared->first_in != pass.iteration) {
                _shared->first_in = pass.iteration;
                _shared->leader   = id();
            } else
                _shared->led = true; // the second tick of this pass: the other actor's comes first
        } else if (_shared->leader == id()) {
            (void) refused_call(*_shared->db, *_out);
            _shared->refused_in = pass.iteration;
        } else {
            _out->same_run_premise = _shared->refused_in == pass.iteration;
            bare_await(*_shared->db, *_out);
            _shared->done = true;
            _shared->db->disconnect();
            broadcast<qb::KillEvent>();
        }
    }

private:
    shared_connection *const _shared;
    bool const               _owner;
};

struct Question : qb::Request<int> {};

/// A refusal where the loop itself runs the program's code: a coroutine a handler resumes, a timer, another connection's
/// completion. The await() is chained on the refused call.
class in_the_loop final : public connected {
public:
    enum class where { inline_coroutine, timer, watcher };

    in_the_loop(seen *out, where w)
        : connected(out)
        , _where(w) {}

    qb::io::async::task<bool>
    onInit() override {
        registerEvent<First>(*this);
        registerEvent<Question>(*this);
        if (!co_await _db.connect(qb::pg::test::dsn_tcp_string()) || !co_await _other.connect(qb::pg::test::dsn_tcp_string()))
            co_return false;
        push<First>(id());
        co_return true;
    }

    void
    on(First const &) {
        if (_where == where::timer)
            qb::io::async::callback([this] { chained(); }, 1ms);
        else if (_where == where::watcher)
            _other.execute("SELECT 3", [this](qb::pg::detail::Transaction &, qb::pg::resultset) { chained(); }, qb::pg::discard_error);
        else
            spawn([this](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
                (void) co_await qb::ask(ctx, id(), Question{}, 30s);
                _out->same_run_premise = _in_handler; // resumed by the handler that routed the answer, not by the scheduler
                chained();
            });
    }

    void
    on(Question &q) {
        _in_handler     = true;
        bool const mine = resolve_ask(q);
        _in_handler     = false;
        if (!mine)
            qb::answer(*this, q, [](Question const &) { return 1; });
    }

private:
    void
    chained() {
        auto &call       = refused_call(_db, *_out);
        _out->awaited_at = loop_events();
        note(*_out, call.await());
        // Neither connection ends under a callback of its own: the program is over in the next deferred call.
        qb::io::async::defer([this] {
            _other.disconnect();
            over();
        });
    }

    where const           _where;
    qb::pg::tcp::database _other;
    bool                  _in_handler = false;
};

/// One engine, one core, `actors` added by `add`: run to its end.
template <typename Add>
void
run_engine(Add &&add) {
    qb::Main engine;
    add(engine);
    engine.start();
    engine.join();
    ASSERT_FALSE(engine.hasError()) << "the engine reports an error";
}

/// What every case needs to be about the refusal it names.
void
expect_premise(seen const &out) {
    EXPECT_EQ(out.refused, 1);
    EXPECT_TRUE(out.in_call) << "the premise: refused inside execute(), its callback told there";
    EXPECT_TRUE(out.same_run_premise) << "the premise: the two runs the case names, one behind the other";
    ASSERT_TRUE(out.awaited) << "the await() never returned";
    EXPECT_EQ(out.answered, 1) << "what the refused statement's callback queued was not covered";
}

/// The await() of another run than the refused call's reports only what it covers.
void
expect_its_own_work_only(seen const &out) {
    expect_premise(out);
    EXPECT_TRUE(out.ok) << "an await() of another run of the program's code reported this refusal, told to its own caller: " << out.error;
}

class AwaitInActors : public qb::pg::test::PgIntegrationTest {};

// 1. Two handlers of one core pass: a statement refused inside the first handler's execute(), whose callback queues work;
// the second handler's bare await() covers that work, and nothing of the first handler's.
TEST_F(AwaitInActors, ABareAwaitInTheNextHandlerOfThePassReportsOnlyWhatItCovers) {
    seen out;
    run_engine([&](qb::Main &engine) { engine.addActor<two_handlers>(0, &out, two_handlers::shape::bare); });
    EXPECT_EQ(out.refused_at, out.awaited_at) << "the premise: the loop invoked nothing between the two handlers";
    expect_its_own_work_only(out);
}

// 2. One handler, the await() chained on the refused call: it reports the refusal, whatever the callback queued.
TEST_F(AwaitInActors, TheAwaitChainedOnTheRefusedCallReportsTheRefusal) {
    seen out;
    run_engine([&](qb::Main &engine) { engine.addActor<two_handlers>(0, &out, two_handlers::shape::chained); });
    expect_premise(out);
    EXPECT_FALSE(out.ok) << "the await() chained on the refused call lost its failure";
    EXPECT_EQ(out.error, out.told);
}

// 3. The second handler awaits a statement of its own: that statement's outcome.
TEST_F(AwaitInActors, AnAwaitInTheNextHandlerReportsItsOwnStatement) {
    seen out;
    run_engine([&](qb::Main &engine) { engine.addActor<two_handlers>(0, &out, two_handlers::shape::own); });
    EXPECT_EQ(out.refused_at, out.awaited_at) << "the premise: the loop invoked nothing between the two handlers";
    expect_its_own_work_only(out);
}

// 4. No actor: two deferred calls one drain of the loop runs, one behind the other.
TEST_F(AwaitInActors, ABareAwaitInTheNextDeferredCallReportsOnlyWhatItCovers) {
    seen out;
    int  runs = 0, refused_run = 0, awaited_run = 0;
    qb::io::async::defer([&] {
        refused_run = runs;
        (void) refused_call(*db_, out);
    });
    qb::io::async::defer([&] {
        awaited_run = runs;
        bare_await(*db_, out);
    });
    for (; runs < 1000 && !out.awaited; ++runs)
        qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_EQ(refused_run, awaited_run) << "the premise: both calls in one drain";
    expect_its_own_work_only(out);
}

// 5. A tick callback refused, then a handler of the next pass. What the refused statement's callback queues leaves in the
// loop's run that begins that pass, so the loop counts an event between the two; were there none, the answer is the same.
TEST_F(AwaitInActors, ABareAwaitInAHandlerOfThePassAfterATickReportsOnlyWhatItCovers) {
    seen out;
    run_engine([&](qb::Main &engine) { engine.addActor<tick_and_handler>(0, &out, tick_and_handler::order::tick_then_handler); });
    RecordProperty("events_between", static_cast<int>(out.awaited_at - out.refused_at));
    expect_its_own_work_only(out);
}

// 6. The last handler of a pass refused, then the tick callback of that same pass. (A pass runs its ticks last: the other
// order is case 5.)
TEST_F(AwaitInActors, ABareAwaitInTheTickAfterAHandlerReportsOnlyWhatItCovers) {
    seen out;
    run_engine([&](qb::Main &engine) { engine.addActor<tick_and_handler>(0, &out, tick_and_handler::order::handler_then_tick); });
    EXPECT_EQ(out.refused_at, out.awaited_at) << "the premise: the loop invoked nothing between the handler and the tick";
    expect_its_own_work_only(out);
}

// 7. Two events that waited for the actor's activation, replayed one behind the other.
TEST_F(AwaitInActors, ABareAwaitInTheNextReplayedEventReportsOnlyWhatItCovers) {
    seen out;
    run_engine([&](qb::Main &engine) { engine.addActor<replayed>(0, &out); });
    EXPECT_EQ(out.refused_at, out.awaited_at) << "the premise: the loop invoked nothing between the two events";
    expect_its_own_work_only(out);
}

// 8. Two actors that share one connection object, in the tick callbacks of one pass.
TEST_F(AwaitInActors, ABareAwaitInAnotherActorsTickReportsOnlyWhatItCovers) {
    shared_connection shared;
    run_engine([&](qb::Main &engine) {
        engine.addActor<sharing>(0, &shared, true);
        engine.addActor<sharing>(0, &shared, false);
    });
    EXPECT_EQ(shared.out.refused_at, shared.out.awaited_at) << "the premise: the loop invoked nothing between the two ticks";
    expect_its_own_work_only(shared.out);
}

// 9. Where the loop runs the program's code -- a coroutine a handler resumes, a timer, another connection's completion --
// the refusal is told to its own callback only, and even the await() chained on the call reports what it covers: 3.3.0's
// answer, kept.
TEST_F(AwaitInActors, ARefusalWhereTheLoopRunsIsToldToItsCallbackOnly) {
    for (auto where : {in_the_loop::where::inline_coroutine, in_the_loop::where::timer, in_the_loop::where::watcher}) {
        SCOPED_TRACE(where == in_the_loop::where::inline_coroutine ? "a coroutine resumed by a handler"
                     : where == in_the_loop::where::timer          ? "a timer"
                                                                   : "another connection's completion");
        seen out;
        run_engine([&](qb::Main &engine) { engine.addActor<in_the_loop>(0, &out, where); });
        expect_its_own_work_only(out);
    }
}

} // namespace await_in_actors_test
