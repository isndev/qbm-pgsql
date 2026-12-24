/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

/** @file unit-body-ownership.cpp
 * @brief System: a unit of work owns its body (Huly QB-1284).
 *
 * `with_transaction(db, body)` is lazy: nothing of it runs before it is awaited. A unit kept -- `auto unit =
 * with_transaction(db, [..] {..});` -- and awaited a statement later is as safe as one awaited in its own expression:
 * the unit's frame owns the body by the rule of the callback statements -- a temporary moved in, a name copied,
 * `std::ref` shared; kept by reference a name whose type cannot be copied or whose class is polymorphic and not final,
 * and a body a frame cannot move into itself. Through 3.3.0 the frame kept a reference to every one of them, and a
 * temporary ends with its expression. A body is a coroutine: it reads its captures out of the object it was called on,
 * at each of its resumptions.
 *
 * The unit runs on a root that has no server, on the thread's event loop: its BEGIN, its body's statement and its
 * COMMIT are answered by hand, in the order the unit queues them. No daemon, no socket, no wait on a time.
 */

#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qbm/pgsql/pgsql.h>

namespace unit_body_ownership_test {

namespace async = qb::io::async;
using qb::pg::transaction_mode;
using qb::pg::with_transaction;
using qb::pg::detail::PreparedStorage;
using qb::pg::detail::Transaction;

/// A connection with no server: what is queued on it stays queued until a case answers it.
class Root final : public Transaction {
public:
    explicit Root(PreparedStorage &storage)
        : Transaction(storage) {}
};

/// What the caller of a unit saw of it.
struct Seen {
    bool        done  = false;
    bool        ok    = false;
    bool        threw = false;
    int         value = 0;
    std::string said;
};

/// The caller: it awaits a unit that was made earlier, in a scope that has ended.
async::task<void>
await_later(async::task<qb::pg::Reply<int>> unit, Seen *seen) {
    try {
        auto reply = co_await std::move(unit);
        seen->ok   = reply.ok();
        if (reply.ok())
            seen->value = reply.result();
        else
            seen->said = reply.error().what();
    } catch (std::exception const &e) {
        seen->threw = true;
        seen->said  = e.what();
    }
    seen->done = true;
}

/// The loop's passes until the unit has queued its next statement on `root`, or its caller is done. A count of
/// passes, never a time: nothing here waits on anything but the scheduler.
[[nodiscard]] bool
queued_or_done(Transaction &root, Seen const &seen) {
    for (int pass = 0; pass < 64 && root.next_transaction() == nullptr && !seen.done; ++pass)
        async::run(EVRUN_NOWAIT);
    return root.next_transaction() != nullptr || seen.done;
}

/// The server's success for the statement at the head of the queue, by hand; then the statement's node leaves.
void
answer(Transaction &root) {
    Transaction *const node = root.next_transaction();
    ASSERT_NE(node, nullptr) << "nothing is queued";
    ASSERT_NE(node->next_query(), nullptr);
    node->pop_query()->on_success();
    (void) root.pop_transaction();
}

/// The unit run to its end: each statement it queues is answered -- its BEGIN, its body's, its COMMIT.
void
run_to_the_end(Transaction &root, Seen const &seen) {
    for (int statement = 0; statement < 8; ++statement) {
        ASSERT_TRUE(queued_or_done(root, seen)) << "the unit neither queued a statement nor ended";
        if (seen.done)
            return;
        answer(root);
    }
    FAIL() << "the unit went on queuing statements";
}

/// The unit, by one overload or the other.
template <typename Body>
[[nodiscard]] async::task<qb::pg::Reply<int>>
unit_of(Transaction &root, bool with_mode, Body &&body) {
    if (with_mode)
        return with_transaction(root, transaction_mode{}, std::forward<Body>(body));
    return with_transaction(root, std::forward<Body>(body));
}

/// What happened to the objects of one body: its copies, its moves, how many are alive, their calls together, and
/// what the body's own frame read of its object when that frame was destroyed.
struct Counts {
    int copies       = 0;
    int moves        = 0;
    int alive        = 0;
    int calls        = 0;
    int read_at_exit = 0;
};

/// A body with state of its own. Its coroutine reads the object it was called on after its resumption, and once more
/// when its frame is destroyed: an object destroyed before that frame reads as `gone`.
class CountedBody {
    static constexpr int gone = -1;

    Counts *_counts;
    int     _value;
    int     _own_calls = 0;

    struct reads_at_exit {
        CountedBody const *body;
        ~reads_at_exit() {
            body->_counts->read_at_exit = body->_value;
        }
    };

public:
    CountedBody(Counts &counts, int value)
        : _counts(&counts)
        , _value(value) {
        ++_counts->alive;
    }
    CountedBody(CountedBody const &other)
        : _counts(other._counts)
        , _value(other._value) {
        ++_counts->alive;
        ++_counts->copies;
    }
    CountedBody(CountedBody &&other) noexcept
        : _counts(other._counts)
        , _value(other._value) {
        ++_counts->alive;
        ++_counts->moves;
    }
    CountedBody &operator=(CountedBody const &) = delete;
    CountedBody &operator=(CountedBody &&)      = delete;
    ~CountedBody() {
        _value = gone;
        --_counts->alive;
    }

    async::task<int>
    operator()(Transaction &tr) {
        ++_own_calls;
        ++_counts->calls;
        const reads_at_exit at_exit{this};
        const auto          reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? _value : gone;
    }
    [[nodiscard]] int
    own_calls() const noexcept {
        return _own_calls;
    }
};

/// A body that can be neither copied nor moved.
struct PinnedBody {
    int calls = 0;
    int value = 0;

    explicit PinnedBody(int v)
        : value(v) {}
    PinnedBody(PinnedBody const &)            = delete;
    PinnedBody &operator=(PinnedBody const &) = delete;

    async::task<int>
    operator()(Transaction &tr) {
        ++calls;
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? value : -1;
    }
};

/// A body that copies and cannot be moved: no frame can take it from the parameter it is given in.
struct CopiedOnlyBody {
    Counts *counts;
    int     value;

    CopiedOnlyBody(Counts &c, int v)
        : counts(&c)
        , value(v) {}
    CopiedOnlyBody(CopiedOnlyBody const &other)
        : counts(other.counts)
        , value(other.value) {
        ++counts->copies;
    }
    CopiedOnlyBody(CopiedOnlyBody &&) = delete;

    async::task<int>
    operator()(Transaction &tr) {
        ++counts->calls;
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? value : -1;
    }
};

/// A body that is a polymorphic class: a copy made through a reference to it may be a slice.
struct BaseBody {
    int copies = 0;

    BaseBody() = default;
    BaseBody(BaseBody const &other)
        : copies(other.copies + 1) {}
    virtual ~BaseBody() = default;

    virtual async::task<int>
    operator()(Transaction &tr) {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 1 : -1;
    }
};

/// The class a base reference really names.
struct DerivedBody : BaseBody {
    async::task<int>
    operator()(Transaction &tr) override {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 2 : -1;
    }
};

/// A caller that awaits a unit in the expression that makes it, of a body that can be neither copied nor moved: the
/// form of 3.3.0, where the body is a temporary of that expression.
async::task<void>
await_in_its_expression(Transaction &root, bool with_mode, Seen *seen) {
    // Two statements, not the two arms of one `?:`: g++ 14.2 runs both arms of a conditional that awaits in each.
    qb::pg::Reply<int> reply = qb::pg::Reply<int>::failure(qb::pg::error::db_error{"not awaited"});
    if (with_mode)
        reply = co_await with_transaction(root, transaction_mode{}, PinnedBody(21));
    else
        reply = co_await with_transaction(root, PinnedBody(21));
    seen->ok = reply.ok();
    if (reply.ok())
        seen->value = reply.result();
    seen->done = true;
}

// What the unit's frame keeps, as a type.
using qb::pg::detail::kept_body_t;
static_assert(std::is_same_v<kept_body_t<CountedBody>, CountedBody>, "a temporary: itself, moved in");
static_assert(std::is_same_v<kept_body_t<CountedBody &>, CountedBody>, "a name: a copy");
static_assert(std::is_same_v<kept_body_t<PinnedBody &>, PinnedBody &>, "a name that cannot be copied: the reference");
static_assert(std::is_same_v<kept_body_t<BaseBody &>, BaseBody &>, "a polymorphic class that is not final, by name: the reference");
static_assert(std::is_same_v<kept_body_t<CopiedOnlyBody &>, CopiedOnlyBody &>, "a name no frame can move into itself: the reference");
static_assert(std::is_same_v<kept_body_t<PinnedBody>, PinnedBody &&>, "a temporary no frame can move into itself: the reference");

/// Each case by both overloads: `with_transaction(db, body)` and `with_transaction(db, mode, body)`.
class UnitBody : public ::testing::TestWithParam<bool> {
protected:
    PreparedStorage storage;
    Root            root{storage};
    Seen            seen;

    void
    SetUp() override {
        async::init();
    }
    /// Whatever coroutine a case left is destroyed before what it points at -- the root, what its caller saw.
    void
    TearDown() override {
        async::coro_scheduler().recycle();
    }
    /// The unit awaited now, by a caller of its own, and run to its end; then the caller's frame -- completed, it holds
    /// the unit -- is destroyed, with every other coroutine the thread owns: none.
    void
    await_and_run(async::task<qb::pg::Reply<int>> unit) {
        async::coro_scheduler().spawn(await_later(std::move(unit), &seen));
        run_to_the_end(root, seen);
        async::coro_scheduler().recycle();
    }
};
INSTANTIATE_TEST_SUITE_P(Overloads, UnitBody, ::testing::Bool());

// The defect of 3.3.0 for a temporary: the closure ended with the expression that made the unit.
TEST_P(UnitBody, MadeFromATemporaryAndAwaitedLaterOwnsItsBody) {
    auto unit =
        unit_of(root, GetParam(), [first = std::make_shared<int>(40), text = std::string(64, 'x')](Transaction &tr) -> async::task<int> {
            const int  before = *first;
            const auto reply  = co_await tr.execute("SELECT 1");
            co_return reply.ok() ? before + static_cast<int>(text.size()) + *first : -1;
        });
    await_and_run(std::move(unit));
    EXPECT_TRUE(seen.ok) << seen.said;
    EXPECT_EQ(seen.value, 144);
}

// The defect of 3.3.0 for a name: the scope that made the unit has ended when the unit is awaited.
TEST_P(UnitBody, MadeFromANameAndAwaitedLaterOwnsACopyOfItsBody) {
    Counts counts;
    {
        auto named = std::make_unique<CountedBody>(counts, 7);
        auto unit  = unit_of(root, GetParam(), *named);
        EXPECT_EQ(counts.copies, 1) << "the unit keeps the caller's object, not one of its own";
        EXPECT_EQ(counts.moves, 1) << "the copy, moved into the frame";
        named.reset();
        EXPECT_EQ(counts.alive, 1) << "the unit's body ended with the caller's";
        await_and_run(std::move(unit));
    }
    EXPECT_TRUE(seen.ok) << seen.said;
    EXPECT_EQ(seen.value, 7);
    EXPECT_EQ(counts.calls, 1);
    EXPECT_EQ(counts.read_at_exit, 7) << "the body was destroyed before its own coroutine's frame";
    EXPECT_EQ(counts.alive, 0) << "the unit's body outlived the unit, or was destroyed twice";
}

TEST_P(UnitBody, ATemporaryBodyIsMovedInNeverCopied) {
    Counts counts;
    {
        auto unit = unit_of(root, GetParam(), CountedBody(counts, 9));
        EXPECT_EQ(counts.copies, 0);
        EXPECT_EQ(counts.moves, 2) << "into the coroutine's parameter, then into its frame: what a unit costs against 3.3.0";
        EXPECT_EQ(counts.alive, 1);
        await_and_run(std::move(unit));
    }
    EXPECT_EQ(seen.value, 9);
    EXPECT_EQ(counts.copies, 0);
    EXPECT_EQ(counts.read_at_exit, 9);
    EXPECT_EQ(counts.alive, 0);
}

// The way back to one shared object, for a body with state of its own.
TEST_P(UnitBody, ABodyGivenThroughStdRefIsTheCallersObject) {
    Counts      counts;
    CountedBody named(counts, 11);
    await_and_run(unit_of(root, GetParam(), std::ref(named)));
    EXPECT_EQ(seen.value, 11);
    EXPECT_EQ(counts.copies, 0);
    EXPECT_EQ(counts.moves, 0);
    EXPECT_EQ(named.own_calls(), 1) << "the caller's own object was not the one called";
    EXPECT_EQ(counts.alive, 1);
}

// What compiled against 3.3.0 compiles, and keeps the reference it kept.
TEST_P(UnitBody, ANamedBodyThatCannotBeCopiedIsKeptByReference) {
    PinnedBody pinned(13);
    await_and_run(unit_of(root, GetParam(), pinned));
    EXPECT_EQ(seen.value, 13);
    EXPECT_EQ(pinned.calls, 1);
}

// The most ordinary edit there is: the lambda given a name, constant, in a scope that ends before the unit is awaited.
TEST_P(UnitBody, MadeFromAConstantNamedLambdaOwnsACopyOfIt) {
    async::task<qb::pg::Reply<int>> unit = [this] {
        const auto body = [first = std::make_shared<int>(40), text = std::string(64, 'x')](Transaction &tr) -> async::task<int> {
            const auto reply = co_await tr.execute("SELECT 1");
            co_return reply.ok() ? *first + static_cast<int>(text.size()) : -1;
        };
        return unit_of(root, GetParam(), body);
    }();
    await_and_run(std::move(unit));
    EXPECT_TRUE(seen.ok) << seen.said;
    EXPECT_EQ(seen.value, 104);
}

// A reference to a base class names an object of another: kept by reference, the derived class answers.
TEST_P(UnitBody, ABaseClassBodyGivenByNameIsAnsweredByTheDerivedClass) {
    DerivedBody derived;
    BaseBody   &base = derived;
    await_and_run(unit_of(root, GetParam(), base));
    EXPECT_EQ(seen.value, 2) << "the base class answered for the derived one";
}

// What compiled against 3.3.0 compiles: a body no frame can move into itself stays the reference it was.
TEST_P(UnitBody, ANamedBodyThatCopiesAndCannotMoveIsKeptByReference) {
    Counts         counts;
    CopiedOnlyBody named(counts, 17);
    await_and_run(unit_of(root, GetParam(), named));
    EXPECT_EQ(seen.value, 17);
    EXPECT_EQ(counts.copies, 0);
    EXPECT_EQ(counts.calls, 1);
}

TEST_P(UnitBody, ATemporaryBodyThatCannotMoveIsAwaitedInItsExpression) {
    async::coro_scheduler().spawn(await_in_its_expression(root, GetParam(), &seen));
    run_to_the_end(root, seen);
    async::coro_scheduler().recycle();
    EXPECT_TRUE(seen.ok);
    EXPECT_EQ(seen.value, 21);
}

// A body that throws after its resumption: what it threw is built from its captures.
TEST_P(UnitBody, ABodyThatThrowsIsOwnedUntilItsFrameIsGone) {
    auto unit =
        unit_of(root, GetParam(),
                [why = std::string("the body refused, with a text long enough to live on the heap")](Transaction &tr) -> async::task<int> {
                    const auto reply = co_await tr.execute("SELECT 1");
                    if (reply.ok())
                        throw std::runtime_error(why);
                    co_return -1;
                });
    await_and_run(std::move(unit));
    EXPECT_TRUE(seen.threw);
    EXPECT_EQ(seen.said, "the body refused, with a text long enough to live on the heap");
}

// A body that aborts: the unit answers the failure it was given, read out of the body's captures.
TEST_P(UnitBody, ABodyThatAbortsIsOwnedUntilItsFrameIsGone) {
    auto unit =
        unit_of(root, GetParam(),
                [why = std::string("the body aborted, with a text long enough to live on the heap")](Transaction &tr) -> async::task<int> {
                    const auto reply = co_await tr.execute("SELECT 1");
                    if (reply.ok())
                        throw qb::pg::transaction_abort{qb::pg::error::db_error{why}};
                    co_return -1;
                });
    await_and_run(std::move(unit));
    EXPECT_FALSE(seen.threw);
    EXPECT_FALSE(seen.ok);
    EXPECT_EQ(seen.said, "the body aborted, with a text long enough to live on the heap");
}

// A unit never awaited sends nothing, and its body ends with it.
TEST_P(UnitBody, AUnitNeverAwaitedDestroysItsBodyOnce) {
    Counts counts;
    {
        CountedBody named(counts, 1);
        const auto  unit = unit_of(root, GetParam(), named);
        EXPECT_EQ(counts.alive, 2);
    }
    EXPECT_EQ(counts.alive, 0);
    EXPECT_EQ(counts.calls, 0);
    EXPECT_EQ(root.next_transaction(), nullptr);
}

// A unit destroyed while its body waits on a statement: the body's own frame goes first, then the body.
TEST_P(UnitBody, AUnitDestroyedWhileItsBodyWaitsDestroysTheBodysFrameFirst) {
    Counts counts;
    async::coro_scheduler().spawn(await_later(unit_of(root, GetParam(), CountedBody(counts, 5)), &seen));
    ASSERT_TRUE(queued_or_done(root, seen));
    answer(root); // BEGIN
    ASSERT_TRUE(queued_or_done(root, seen));
    ASSERT_FALSE(seen.done);
    ASSERT_EQ(counts.calls, 1) << "the body is not waiting on its statement";
    async::coro_scheduler().recycle(); // every coroutine of the thread, the unit and its caller, destroyed where it waits
    EXPECT_EQ(counts.read_at_exit, 5) << "the body was destroyed before its own coroutine's frame";
    EXPECT_EQ(counts.alive, 0);
    answer(root); // the body's statement: nobody waits on it any more
    EXPECT_FALSE(seen.done);
}

} // namespace unit_body_ownership_test
