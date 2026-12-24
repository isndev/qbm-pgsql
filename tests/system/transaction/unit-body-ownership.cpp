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
 * `std::ref` shared. Kept by reference, by name or as a temporary: a body the frame cannot take by the two
 * initialisations a frame performs, one whose class is polymorphic and not final, one aligned past what the frame's
 * allocator guarantees, and a function. Through 3.3.0 the frame kept a reference to every body, and a temporary ends
 * with its expression. A body is a coroutine: it reads its captures out of the object it was called on, at each of
 * its resumptions.
 *
 * The unit runs on a root that has no server, on the thread's event loop: its BEGIN, its body's statement and its
 * COMMIT are answered by hand, in the order the unit queues them. No daemon, no socket, no wait on a time.
 */

#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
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

/// What happened to the objects of one body, written by them as it happens and read by the case alone: no case reads
/// a body to learn whether that body is alive. `ended` is the order of the ends: "body <serial>" for an object of the
/// body, "frame" for the frame of the body's own coroutine.
struct Counts {
    int                      copies = 0;
    int                      moves  = 0;
    int                      alive  = 0;
    int                      calls  = 0;
    int                      made   = 0; ///< the serial of the last object made: the one a unit that owns its body holds
    std::vector<std::string> ended;
};

/// How a body ends, once its statement is answered.
enum class Ends { returning, throwing, aborting };

/// A body with state of its own. Its coroutine reads the object it was called on after its resumption: the value it
/// returns and the text it throws are members.
class CountedBody {
    Counts     *_counts;
    int         _value;
    Ends        _ends;
    int         _serial;
    int         _own_calls = 0;
    std::string _text      = "the body's own text, long enough to live on the heap";

    /// Destroyed with the frame of the body's coroutine, it writes that end down. It holds the log, never the body.
    struct frame_end {
        Counts *counts;
        ~frame_end() {
            counts->ended.emplace_back("frame");
        }
    };

public:
    CountedBody(Counts &counts, int value, Ends ends = Ends::returning)
        : _counts(&counts)
        , _value(value)
        , _ends(ends)
        , _serial(++counts.made) {
        ++_counts->alive;
    }
    CountedBody(CountedBody const &other)
        : _counts(other._counts)
        , _value(other._value)
        , _ends(other._ends)
        , _serial(++other._counts->made) {
        ++_counts->alive;
        ++_counts->copies;
    }
    CountedBody(CountedBody &&other) noexcept
        : _counts(other._counts)
        , _value(other._value)
        , _ends(other._ends)
        , _serial(++other._counts->made) {
        ++_counts->alive;
        ++_counts->moves;
    }
    CountedBody &operator=(CountedBody const &) = delete;
    CountedBody &operator=(CountedBody &&)      = delete;
    ~CountedBody() {
        --_counts->alive;
        _counts->ended.push_back("body " + std::to_string(_serial));
    }

    async::task<int>
    operator()(Transaction &tr) {
        ++_own_calls;
        ++_counts->calls;
        const frame_end at_exit{_counts};
        const auto      reply = co_await tr.execute("SELECT 1");
        if (!reply.ok())
            co_return -1;
        if (_ends == Ends::throwing)
            throw std::runtime_error(_text);
        if (_ends == Ends::aborting)
            throw qb::pg::transaction_abort{qb::pg::error::db_error{_text}};
        co_return _value;
    }
    [[nodiscard]] int
    own_calls() const noexcept {
        return _own_calls;
    }
};

/// The body a unit owns -- the last object made -- ended once, and after the frame of its own coroutine, which read it.
void
expect_the_owned_body_ended_after_its_frame(Counts const &counts) {
    const std::string owned = "body " + std::to_string(counts.made);
    const auto        frame = std::find(counts.ended.begin(), counts.ended.end(), "frame");
    const auto        body  = std::find(counts.ended.begin(), counts.ended.end(), owned);
    ASSERT_NE(frame, counts.ended.end()) << "the frame of the body's coroutine never ended";
    ASSERT_NE(body, counts.ended.end()) << "the unit's body never ended";
    EXPECT_LT(frame - counts.ended.begin(), body - counts.ended.begin()) << "the body ended before the frame of its own coroutine";
    EXPECT_EQ(std::count(counts.ended.begin(), counts.ended.end(), owned), 1) << "the unit's body ended twice";
}

/// Every object of the body ended, each once.
void
expect_every_body_ended_once(Counts const &counts) {
    for (int serial = 1; serial <= counts.made; ++serial)
        EXPECT_EQ(std::count(counts.ended.begin(), counts.ended.end(), "body " + std::to_string(serial)), 1) << "body " << serial;
}

/// A counted body whose call is const: what a const name has to be.
struct SteadyBody {
    Counts *counts;
    int     value;

    SteadyBody(Counts &c, int v)
        : counts(&c)
        , value(v) {
        ++counts->alive;
    }
    SteadyBody(SteadyBody const &other)
        : counts(other.counts)
        , value(other.value) {
        ++counts->alive;
        ++counts->copies;
    }
    SteadyBody(SteadyBody &&other) noexcept
        : counts(other.counts)
        , value(other.value) {
        ++counts->alive;
        ++counts->moves;
    }
    ~SteadyBody() {
        --counts->alive;
    }

    async::task<int>
    operator()(Transaction &tr) const {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? value : -1;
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

/// A body whose copy is `explicit`: its name initialises no by-value parameter, the way a coroutine takes what it owns.
struct ExplicitCopyBody {
    int calls = 0;

    ExplicitCopyBody()                                  = default;
    explicit ExplicitCopyBody(ExplicitCopyBody const &) = default;
    ExplicitCopyBody(ExplicitCopyBody &&)               = default;

    async::task<int>
    operator()(Transaction &tr) {
        ++calls;
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 23 : -1;
    }
};

/// A body that only moves, and whose move is `explicit`: no temporary of it initialises a by-value parameter.
struct ExplicitMoveBody {
    ExplicitMoveBody()                             = default;
    ExplicitMoveBody(ExplicitMoveBody const &)     = delete;
    explicit ExplicitMoveBody(ExplicitMoveBody &&) = default;

    async::task<int>
    operator()(Transaction &tr) const {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 25 : -1;
    }
};

/// A body that only moves: a const object of it cannot be moved from.
struct MovedOnlyBody {
    MovedOnlyBody()                      = default;
    MovedOnlyBody(MovedOnlyBody const &) = delete;
    MovedOnlyBody(MovedOnlyBody &&)      = default;

    async::task<int>
    operator()(Transaction &tr) const {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 27 : -1;
    }
};

/// A body whose move is `explicit` and whose copy is not: a temporary of it is owned all the same, by its copy.
struct CopiedForItsExplicitMoveBody : CountedBody {
    using CountedBody::CountedBody;
    CopiedForItsExplicitMoveBody(CopiedForItsExplicitMoveBody const &)     = default;
    explicit CopiedForItsExplicitMoveBody(CopiedForItsExplicitMoveBody &&) = default;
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

/// A polymorphic class that is final: no reference to it names anything else, a copy of it is whole.
struct SealedBody final : BaseBody {
    async::task<int>
    operator()(Transaction &tr) override {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 3 : -1;
    }
};

/// What the frame allocator guarantees of the address of a frame: a cache line.
inline constexpr std::size_t frame_alignment = async::detail::CoroutineFrameAllocator::kAlign;

/// A body aligned as `Alignment` asks. Its coroutine says where the object it was called on sits: a body that is not
/// where its type wants it answers -2.
template <std::size_t Alignment>
struct alignas(Alignment) AlignedBody {
    int calls = 0;

    async::task<int>
    operator()(Transaction &tr) {
        ++calls;
        const bool in_its_place = reinterpret_cast<std::uintptr_t>(this) % Alignment == 0;
        const auto reply        = co_await tr.execute("SELECT 1");
        co_return !reply.ok() ? -1 : in_its_place ? 29 : -2;
    }
};
/// Aligned past what a frame can give: kept by reference.
using WideBody = AlignedBody<2 * frame_alignment>;
/// Aligned to exactly what a frame gives: owned.
using LineBody = AlignedBody<frame_alignment>;

/// A body that is a function.
async::task<int>
free_body(Transaction &tr) {
    const auto reply = co_await tr.execute("SELECT 1");
    co_return reply.ok() ? 31 : -1;
}

/// A body whose three calls answer differently: of a plain object, of a const object, of an rvalue.
struct QualifiedBody {
    async::task<int>
    operator()(Transaction &tr) & {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 3 : -1;
    }
    async::task<int>
    operator()(Transaction &tr) const & {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 4 : -1;
    }
    async::task<int>
    operator()(Transaction &tr) && {
        const auto reply = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? 5 : -1;
    }
};

// The temporaries no frame can own, each made by a name: what `Maker::make()` returns is the temporary given.
struct a_pinned_body {
    [[nodiscard]] static PinnedBody
    make() {
        return PinnedBody(21);
    }
};
struct a_body_whose_only_move_is_explicit {
    [[nodiscard]] static ExplicitMoveBody
    make() {
        return ExplicitMoveBody{};
    }
};
struct a_const_body_that_only_moves { // what `std::move` of a const name gives: a const rvalue
    [[nodiscard]] static const MovedOnlyBody
    make() {
        return MovedOnlyBody{};
    }
};

/// A caller that awaits a unit in the expression that makes it, of a body no frame can own: the form of 3.3.0, where
/// the body is a temporary of that expression, alive until the unit has ended.
template <typename Maker>
async::task<void>
await_in_its_expression(Transaction &root, bool with_mode, Seen *seen) {
    auto reply = co_await unit_of(root, with_mode, Maker::make());
    seen->ok   = reply.ok();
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
static_assert(std::is_same_v<kept_body_t<BaseBody>, BaseBody &&>,
              "a polymorphic class that is not final, moved: the reference -- it may be std::move of a reference to a base");
static_assert(std::is_same_v<kept_body_t<SealedBody>, SealedBody>, "a final polymorphic class, moved: itself, whole");
static_assert(std::is_same_v<kept_body_t<SealedBody &>, SealedBody>, "a final polymorphic class by name: a copy, whole");
static_assert(std::is_same_v<kept_body_t<WideBody &>, WideBody &>, "a name aligned past what a frame can give: the reference");
static_assert(std::is_same_v<kept_body_t<WideBody>, WideBody &&>, "the same as a temporary: the reference");
static_assert(std::is_same_v<kept_body_t<LineBody &>, LineBody>, "a name aligned to what a frame gives: a copy");
static_assert(std::is_same_v<kept_body_t<LineBody>, LineBody>, "the same as a temporary: itself, moved in");
static_assert(std::is_same_v<kept_body_t<async::task<int> (&)(Transaction &)>, async::task<int> (&)(Transaction &)>,
              "a function: the reference to it, as through 3.3.0");
static_assert(std::is_same_v<kept_body_t<async::task<int> (*)(Transaction &)>, async::task<int> (*)(Transaction &)>,
              "the address of a function: itself");
// The test is the two initialisations a frame performs: its parameter copy-initialised from what is given, its own
// copy built from that parameter.
static_assert(std::is_same_v<kept_body_t<ExplicitCopyBody &>, ExplicitCopyBody &>, "a name whose copy is explicit: the reference");
static_assert(std::is_same_v<kept_body_t<ExplicitCopyBody>, ExplicitCopyBody>, "the same as a temporary: itself, moved in");
static_assert(std::is_same_v<kept_body_t<ExplicitMoveBody>, ExplicitMoveBody &&>, "a temporary whose only move is explicit: the reference");
static_assert(std::is_same_v<kept_body_t<const MovedOnlyBody>, const MovedOnlyBody &&>, "a const object that only moves: the reference");
static_assert(std::is_same_v<kept_body_t<MovedOnlyBody>, MovedOnlyBody>, "the same, not const: itself, moved in");
static_assert(std::is_same_v<kept_body_t<CopiedForItsExplicitMoveBody>, CopiedForItsExplicitMoveBody>,
              "a temporary that a copy can take: owned, never a reference to a temporary a frame can own");
static_assert(std::is_same_v<kept_body_t<const CountedBody &>, CountedBody>, "a const name: a copy; the call carries the const, not the frame");
static_assert(std::is_same_v<kept_body_t<const CountedBody>, CountedBody>, "a const object moved: a copy");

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
    /// What a unit answers, run to its end on its own.
    [[nodiscard]] int
    value_of(async::task<qb::pg::Reply<int>> unit) {
        seen = Seen{};
        await_and_run(std::move(unit));
        return seen.ok ? seen.value : -1;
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

// The defect of 3.3.0 for a temporary: the closure ended with the expression that made the unit. What the closure
// holds says whether it is alive, before anything is read through it.
TEST_P(UnitBody, MadeFromATemporaryAndAwaitedLaterOwnsItsBody) {
    const auto first = std::make_shared<int>(40);
    auto       unit  = unit_of(root, GetParam(), [first, text = std::string(64, 'x')](Transaction &tr) -> async::task<int> {
        const int  before = *first;
        const auto reply  = co_await tr.execute("SELECT 1");
        co_return reply.ok() ? before + static_cast<int>(text.size()) + *first : -1;
    });
    ASSERT_EQ(first.use_count(), 2) << "the closure ended with the expression that made the unit";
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
        ASSERT_EQ(counts.copies, 1) << "the unit keeps the caller's object, not one of its own";
        ASSERT_EQ(counts.moves, 1) << "the copy, moved into the frame";
        named.reset();
        ASSERT_EQ(counts.alive, 1) << "the unit's body ended with the caller's";
        await_and_run(std::move(unit));
    }
    EXPECT_TRUE(seen.ok) << seen.said;
    EXPECT_EQ(seen.value, 7);
    EXPECT_EQ(counts.calls, 1);
    expect_the_owned_body_ended_after_its_frame(counts);
    EXPECT_EQ(counts.alive, 0) << "the unit's body outlived the unit";
}

TEST_P(UnitBody, ATemporaryBodyIsMovedInNeverCopied) {
    Counts counts;
    {
        auto unit = unit_of(root, GetParam(), CountedBody(counts, 9));
        ASSERT_EQ(counts.copies, 0);
        ASSERT_EQ(counts.moves, 2) << "into the coroutine's parameter, then into its frame: what a unit costs against 3.3.0";
        ASSERT_EQ(counts.alive, 1) << "the temporary ended with its expression, and no unit holds its body";
        await_and_run(std::move(unit));
    }
    EXPECT_EQ(seen.value, 9);
    EXPECT_EQ(counts.copies, 0);
    expect_the_owned_body_ended_after_its_frame(counts);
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
    const auto                      first = std::make_shared<int>(40);
    async::task<qb::pg::Reply<int>> unit  = [this, &first] {
        const auto body = [first, text = std::string(64, 'x')](Transaction &tr) -> async::task<int> {
            const auto reply = co_await tr.execute("SELECT 1");
            co_return reply.ok() ? *first + static_cast<int>(text.size()) : -1;
        };
        return unit_of(root, GetParam(), body);
    }();
    ASSERT_EQ(first.use_count(), 2) << "no copy of the named lambda outlived the scope that named it";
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

// `std::move` of a reference to a base names an object of another class all the same: built by the type it is named
// with, the unit's body would be the base alone, and the base's statements would run. Kept by reference, as through 3.3.0.
TEST_P(UnitBody, ABaseClassBodyGivenByStdMoveIsAnsweredByTheDerivedClass) {
    DerivedBody derived;
    BaseBody   &base = derived;
    await_and_run(unit_of(root, GetParam(), std::move(base)));
    EXPECT_EQ(seen.value, 2) << "the base class answered for the derived one";
    EXPECT_EQ(derived.copies, 0);
}

// A final class is the whole object whatever names it: owned, as any body.
TEST_P(UnitBody, AFinalPolymorphicBodyIsOwned) {
    auto unit = unit_of(root, GetParam(), SealedBody{});
    await_and_run(std::move(unit));
    EXPECT_EQ(seen.value, 3);
}

// A function is a body, given by its name: through 3.3.0 the unit kept the reference to it, and it does.
TEST_P(UnitBody, ABodyThatIsAFunctionIsGivenByItsName) {
    EXPECT_EQ(value_of(unit_of(root, GetParam(), free_body)), 31);
    EXPECT_EQ(value_of(unit_of(root, GetParam(), &free_body)), 31);
    async::task<int> (*named)(Transaction &) = free_body;
    EXPECT_EQ(value_of(unit_of(root, GetParam(), named)), 31);
}

// The body is called as it was given, as through 3.3.0: a name as a plain object, a const name as a const object, a
// temporary as an rvalue; a const object given by `std::move` is a const rvalue, which the const call takes.
TEST_P(UnitBody, ABodyIsCalledWithTheQualificationAndTheCategoryItWasGivenIn) {
    QualifiedBody       name;
    const QualifiedBody const_name;
    EXPECT_EQ(value_of(unit_of(root, GetParam(), name)), 3);
    EXPECT_EQ(value_of(unit_of(root, GetParam(), const_name)), 4);
    EXPECT_EQ(value_of(unit_of(root, GetParam(), QualifiedBody{})), 5);
    EXPECT_EQ(value_of(unit_of(root, GetParam(), std::move(const_name))), 4);
}

// A frame is laid out from the address its allocator returns, aligned to a cache line and no further: a body aligned
// past it stays where its caller put it, as through 3.3.0.
TEST_P(UnitBody, ABodyAlignedPastWhatAFrameGivesIsKeptByReference) {
    WideBody named;
    await_and_run(unit_of(root, GetParam(), named));
    EXPECT_EQ(seen.value, 29) << "-2: the body was called where its type forbids it to sit";
    EXPECT_EQ(named.calls, 1) << "the caller's own object was not the one called";
}

// The control: a body aligned to what the allocator guarantees is owned, and sits in its place inside the frame.
TEST_P(UnitBody, ABodyAlignedToWhatAFrameGivesIsOwnedInItsPlace) {
    LineBody named;
    await_and_run(unit_of(root, GetParam(), named));
    EXPECT_EQ(seen.value, 29) << "-2: the frame put its body where its type forbids it to sit";
    EXPECT_EQ(named.calls, 0) << "the caller's object was called, not the unit's copy";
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
    async::coro_scheduler().spawn(await_in_its_expression<a_pinned_body>(root, GetParam(), &seen));
    run_to_the_end(root, seen);
    async::coro_scheduler().recycle();
    EXPECT_TRUE(seen.ok);
    EXPECT_EQ(seen.value, 21);
}

// What compiled against 3.3.0 compiles: a name whose copy is `explicit` initialises no parameter, and stays the
// reference it was.
TEST_P(UnitBody, ANamedBodyWhoseCopyIsExplicitIsKeptByReference) {
    ExplicitCopyBody named;
    await_and_run(unit_of(root, GetParam(), named));
    EXPECT_EQ(seen.value, 23);
    EXPECT_EQ(named.calls, 1) << "the caller's own object was not the one called";
}

TEST_P(UnitBody, ATemporaryBodyWhoseOnlyMoveIsExplicitIsAwaitedInItsExpression) {
    async::coro_scheduler().spawn(await_in_its_expression<a_body_whose_only_move_is_explicit>(root, GetParam(), &seen));
    run_to_the_end(root, seen);
    async::coro_scheduler().recycle();
    EXPECT_TRUE(seen.ok);
    EXPECT_EQ(seen.value, 25);
}

TEST_P(UnitBody, AConstBodyThatOnlyMovesIsAwaitedInItsExpression) {
    async::coro_scheduler().spawn(await_in_its_expression<a_const_body_that_only_moves>(root, GetParam(), &seen));
    run_to_the_end(root, seen);
    async::coro_scheduler().recycle();
    EXPECT_TRUE(seen.ok);
    EXPECT_EQ(seen.value, 27);
}

// Never a reference to a temporary a frame can own: where the move is `explicit` and the copy is not, the copy takes it.
TEST_P(UnitBody, ATemporaryBodyACopyCanTakeIsOwnedByThatCopy) {
    Counts counts;
    {
        auto unit = unit_of(root, GetParam(), CopiedForItsExplicitMoveBody(counts, 19));
        ASSERT_EQ(counts.alive, 1) << "the temporary ended with its expression, and no unit holds its body";
        EXPECT_EQ(counts.copies, 1) << "into the coroutine's parameter: its move is explicit";
        EXPECT_EQ(counts.moves, 1) << "into the frame, which builds its copy directly";
        await_and_run(std::move(unit));
    }
    EXPECT_EQ(seen.value, 19);
    EXPECT_EQ(counts.alive, 0);
}

// A const name is copied once and moved once, as a name that is not const: the frame's parameter carries no const.
TEST_P(UnitBody, AConstNamedBodyCostsOneCopyAndOneMove) {
    Counts counts;
    {
        const SteadyBody named(counts, 37);
        auto             unit = unit_of(root, GetParam(), named);
        ASSERT_EQ(counts.copies, 1);
        ASSERT_EQ(counts.moves, 1) << "a const parameter enters its frame by a second copy";
        await_and_run(std::move(unit));
    }
    EXPECT_EQ(seen.value, 37);
    EXPECT_EQ(counts.alive, 0);
}

// A body that throws after its resumption: what it threw is built from its own state.
TEST_P(UnitBody, ABodyThatThrowsIsOwnedUntilItsFrameIsGone) {
    Counts counts;
    auto   unit = unit_of(root, GetParam(), CountedBody(counts, 0, Ends::throwing));
    ASSERT_EQ(counts.alive, 1) << "the temporary ended with its expression, and no unit holds its body";
    await_and_run(std::move(unit));
    EXPECT_TRUE(seen.threw);
    EXPECT_EQ(seen.said, "the body's own text, long enough to live on the heap");
    expect_the_owned_body_ended_after_its_frame(counts);
    EXPECT_EQ(counts.alive, 0);
}

// A body that aborts: the unit answers the failure it was given, read out of the body's own state.
TEST_P(UnitBody, ABodyThatAbortsIsOwnedUntilItsFrameIsGone) {
    Counts counts;
    auto   unit = unit_of(root, GetParam(), CountedBody(counts, 0, Ends::aborting));
    ASSERT_EQ(counts.alive, 1) << "the temporary ended with its expression, and no unit holds its body";
    await_and_run(std::move(unit));
    EXPECT_FALSE(seen.threw);
    EXPECT_FALSE(seen.ok);
    EXPECT_EQ(seen.said, "the body's own text, long enough to live on the heap");
    expect_the_owned_body_ended_after_its_frame(counts);
    EXPECT_EQ(counts.alive, 0);
}

// A unit never awaited sends nothing, and its body ends with it.
TEST_P(UnitBody, AUnitNeverAwaitedDestroysItsBodyOnce) {
    Counts counts;
    {
        CountedBody named(counts, 1);
        const auto  unit = unit_of(root, GetParam(), named);
        ASSERT_EQ(counts.alive, 2);
    }
    EXPECT_EQ(counts.alive, 0);
    expect_every_body_ended_once(counts);
    EXPECT_EQ(counts.calls, 0);
    EXPECT_EQ(root.next_transaction(), nullptr);
}

// A unit destroyed while its body waits on a statement: the body's own frame goes first, then the body.
TEST_P(UnitBody, AUnitDestroyedWhileItsBodyWaitsDestroysTheBodysFrameFirst) {
    Counts counts;
    auto   unit = unit_of(root, GetParam(), CountedBody(counts, 5));
    ASSERT_EQ(counts.alive, 1) << "the temporary ended with its expression, and no unit holds its body";
    async::coro_scheduler().spawn(await_later(std::move(unit), &seen));
    ASSERT_TRUE(queued_or_done(root, seen));
    answer(root); // BEGIN
    ASSERT_TRUE(queued_or_done(root, seen));
    ASSERT_FALSE(seen.done);
    ASSERT_EQ(counts.calls, 1) << "the body is not waiting on its statement";
    async::coro_scheduler().recycle(); // every coroutine of the thread, the unit and its caller, destroyed where it waits
    expect_the_owned_body_ended_after_its_frame(counts);
    EXPECT_EQ(counts.alive, 0);
    answer(root); // the body's statement: nobody waits on it any more
    EXPECT_FALSE(seen.done);
}

} // namespace unit_body_ownership_test
