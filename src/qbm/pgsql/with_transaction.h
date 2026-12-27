/**
 * @file with_transaction.h
 * @brief Coroutine sugar: `co_await with_transaction(tr, body)` — BEGIN, body, COMMIT or
 *
 *        ROLLBACK.
 *
 * Included from `pgsql.h`. Requires `<qb/io/async/coroutine.h>` usage in the translation
 * unit.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <concepts>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

#include <qb/io/async/coroutine.h>
#include <qb/utility/compat.h>
#include <qb/utility/owned_callable.h>

#include "./commands.h" // pg_not_connected_error(), begin_watched(), block_owner, sync_point(), resumed_error()
#include "./common.h"
#include "./pg_reply.h"
#include "./transaction.h"

/// Kept out of the frame of the coroutine that calls it, by a compiler that keeps the temporaries of what it inlines there.
#if defined(_MSC_VER) && !defined(__clang__)
#define QBM_PGSQL_OUT_OF_FRAME __declspec(noinline)
#else
#define QBM_PGSQL_OUT_OF_FRAME
#endif

namespace qb::pg::detail {

/**
 * @brief Extracts the value type carried by a `qb::io::async::task<T>`.
 *
 * Primary template is intentionally left undefined; only the `task<T>` specialization is
 * valid, so any non-`task` argument fails substitution.
 *
 * @tparam Task An instantiation of `qb::io::async::task`.
 */
template <typename Task>
struct pg_task_result;

/**
 * @brief Specialization yielding the awaited value type of a `qb::io::async::task<T>`.
 *
 * @tparam T The value produced by the task (`type == T`).
 */
template <typename T>
struct pg_task_result<qb::io::async::task<T>> {
    using type = T;
};

/**
 * @brief Value type produced by calling @p F with a `Transaction&`.
 *
 * Equals `T` where `f(tr)` returns `qb::io::async::task<T>` (`void` for `task<void>`).
 *
 * @tparam F A callable invocable as `f(Transaction&)` returning a `qb::io::async::task`.
 */
template <typename F>
using pg_with_transaction_value_t = typename pg_task_result<std::invoke_result_t<std::decay_t<F> &, Transaction &>>::type;

/**
 * @brief Constrains @p F to a transaction body usable by `with_transaction`.
 *
 * Satisfied when @p F is invocable as `f(Transaction&)` and the result is a
 * `qb::io::async::task<T>` (so `pg_with_transaction_value_t<F>` is well-formed).
 *
 * @tparam F The candidate transaction-body callable.
 */
template <typename F>
concept pg_with_transaction_fn = std::invocable<std::decay_t<F> &, Transaction &>
                                 && requires { typename pg_task_result<std::invoke_result_t<std::decay_t<F> &, Transaction &>>::type; };

/// The result of a body whose transaction FAILED -- a statement of it failed and the body went on: PostgreSQL would answer
/// its COMMIT with ROLLBACK; it is rolled back, nothing of it committed (25P02) (Huly QB-1283).
inline error::db_error
failed_transaction_error() {
    return error::db_error{
        "with_transaction: the transaction had failed (a statement of the body failed and the body went on): it "
        "was rolled back, nothing of it committed",
        "ERROR",
        "25P02",
        {}
    };
}

/// A block is open, being begun or being rolled back on the connection: not this unit's to run in -- one text for each.
inline error::db_error
nested_transaction_error() {
    return error::client_error{"with_transaction: a transaction block is open, being begun or being rolled back on this connection; units "
                               "do not nest (a SAVEPOINT inside a unit); after a deadline, retry once the abandoned block has ended "
                               "-- with the session, should the server refuse its ROLLBACK"};
}

/// Whether a block its body ended itself ended by a statement the server accepted -- a COMMIT, a ROLLBACK, a PREPARE
/// TRANSACTION --: the body's own outcome, the unit's success.
[[nodiscard]] inline bool
body_ended_well(block_watch const &watch) noexcept {
    using end_type = block_watch::end_type;
    return watch.how == end_type::committed || watch.how == end_type::rolled_back || watch.how == end_type::prepared;
}

/// What the unit is told where it did not (body_ended_well()): the failure answered against it, or the session's end.
[[nodiscard]] inline std::optional<error::db_error>
body_ended_failure(block_watch const &watch) {
    using end_type = block_watch::end_type;
    if (watch.how == end_type::lost || doubt_of(watch.how) != plain_end::none) // never sent, or sent and never answered
        return lost_block_failure(watch.how == end_type::lost ? plain_end::lost : doubt_of(watch.how));
    if (watch.error)
        return *watch.error;
    return failed_transaction_error();
}

/// A block open on the connection that no unit and no stream owns: one plain SQL opened -- a body's `COMMIT; BEGIN`, or
/// a statement of another coroutine on the same connection -- on the session `session` counts, the unit's own: a unit
/// sends nothing on a session it did not begin in (Huly QB-1283).
[[nodiscard]] inline bool
plain_block_open(Transaction const &tr, std::uint64_t session, bool alive) noexcept { // `alive` read first: gone, false
    return alive && tr.sessions_ended_now() == session && tr.in_transaction() && !tr.block_owned();
}

/// The unit's wait for one statement: whether it succeeded, its error moved into `failure` where it is to be told: a unit
/// asks nothing of an answer that could throw before its block has ended -- no copy of its texts --, for a block its body
/// opened by plain SQL has no owner and would stay open. The reply never enters the unit's frame: this and the functions
/// below keep out of it what one wait or one answer needs. A coroutine's frame holds what every one of its waits may
/// keep, whichever a run takes, and cl gives a place of its own to each temporary, those of the functions it inlines
/// too. Past the largest frame the pool keeps, a frame is an aligned ::operator new and its delete at every unit, which
/// 3.3.0's was under cl and nowhere else (Huly QB-1283, QB-1284).
template <typename T>
struct unit_wait {
    pg_reply_awaiter<T>             statement;
    std::optional<error::db_error> *failure = nullptr;

    [[nodiscard]] bool
    await_ready() const noexcept {
        return statement.await_ready();
    }
    template <typename Promise>
    bool
    await_suspend(std::coroutine_handle<Promise> h) { // awaiter-tracking: recorded by the statement's own awaiter
        return statement.await_suspend(h);
    }
    QBM_PGSQL_OUT_OF_FRAME bool
    await_resume() {
        return statement.succeeded(failure);
    }
};

/// The record of a unit's block.
[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME inline std::shared_ptr<block_watch>
unit_watch() {
    auto watch  = std::make_shared<block_watch>();
    watch->unit = true;
    return watch;
}

[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME inline unit_wait<resultset>
unit_begin(Transaction &tr, transaction_mode mode, block_owner const &owner, std::optional<error::db_error> &failure) {
    return unit_wait<resultset>{begin_watched(tr, mode, owner.watch), &failure};
}

/// The three below send nothing once the connection is gone (while_alive).
[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME inline unit_wait<resultset>
unit_commit(Transaction &tr, liveness const &alive, std::optional<error::db_error> &failure) {
    return unit_wait<resultset>{while_alive<resultset>(alive, [&tr] { return tr.commit(); }), &failure};
}

[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME inline unit_wait<resultset>
unit_rollback(Transaction &tr, liveness const &alive) {
    return unit_wait<resultset>{while_alive<resultset>(alive, [&tr] { return tr.rollback(); })};
}

/// Every statement queued before has had its ReadyForQuery.
[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME inline unit_wait<void>
unit_sync_point(Transaction &tr, liveness const &alive) {
    return unit_wait<void>{while_alive<void>(alive, [&tr] { return sync_point(tr); })};
}

/// At a sync point, the ROLLBACK of the unit's block if the server's word leaves it open: after a BEGIN whose string
/// opened the block then failed, after a COMMIT that failed. Its frame is asked for on these paths alone, as the next one's.
QBM_PGSQL_OUT_OF_FRAME inline qb::io::async::task<void>
unit_rollback_at_sync_point(Transaction &tr, block_owner const &owner) {
    (void) co_await unit_sync_point(tr, owner.alive);
    if (owner.watch->live())
        (void) co_await unit_rollback(tr, owner.alive);
}

/// The end of a unit whose body ended the block itself: how it ended is its outcome (body_ended_well()), its failure put
/// in `failure`, empty until then, once nothing is left to end (body_ended_failure() writes a text).
/// A block open now that plain SQL opened on the unit's own session -- the body's `COMMIT; BEGIN`, or another
/// coroutine's -- is ended by what the unit answers, never left open: COMMIT when it answers success, as through
/// 3.3.0 a unit committed what was open when its body returned, and that COMMIT's failure is the unit's; ROLLBACK
/// when it answers a failure -- what the unit sends commits nothing of a failed unit; a COMMIT its body sent itself
/// stands. On a session it did not begin in, nothing is sent: a block plain SQL left open there when that session
/// ended -- its record says, whatever came after, its connection destroyed too -- was never committed (3.3.0's
/// refusal) or its COMMIT was in flight: the unit's failure. A block a unit or a stream opened is its owner's.
QBM_PGSQL_OUT_OF_FRAME inline qb::io::async::task<void>
unit_end_after_its_body_ended_the_block(Transaction &tr, block_owner const &owner, std::uint64_t session,
                                        std::optional<error::db_error> &failure) {
    const bool well = body_ended_well(*owner.watch);
    if (plain_block_open(tr, session, owner.alive.alive())) {
        if (!well) {
            (void) co_await unit_rollback(tr, owner.alive);
        } else if (!co_await unit_commit(tr, owner.alive, failure)) {
            (void) co_await unit_sync_point(tr, owner.alive);
            if (plain_block_open(tr, session, owner.alive.alive()))
                (void) co_await unit_rollback(tr, owner.alive);
        }
    } else if (well) { // what the unit's own session left of a plain block, in its record
        failure = lost_block_failure(owner.alive.lost_in_session(session));
    }
    if (!well)
        failure = body_ended_failure(*owner.watch);
}

/// The unit's failure is `error()`.
template <typename Error>
QBM_PGSQL_OUT_OF_FRAME void
unit_fails(std::optional<error::db_error> &failure, Error (*error)()) {
    failure.emplace(error());
}

/// The error of its body's transaction_abort, copied: that object is the body's own. What the copy throws is rethrown as
/// the body's exceptions are, once the block has ended.
[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME inline std::exception_ptr
unit_aborts(std::optional<error::db_error> &failure, ::qb::pg::transaction_abort const &abort) noexcept {
    try {
        failure.emplace(abort.err);
        return nullptr;
    } catch (...) {
        return std::current_exception();
    }
}

/// The body's coroutine.
template <typename F>
[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME decltype(auto)
unit_body(F &&f, Transaction &tr) {
    return std::invoke(std::forward<F>(f), tr);
}

/// What the unit answers: its failure, as its frame is told it once resumed (resumed_error()), else the body's value.
template <typename T, typename Held>
[[nodiscard]] QBM_PGSQL_OUT_OF_FRAME ::qb::pg::Reply<T>
unit_answer(liveness const &alive, std::optional<error::db_error> &failure, [[maybe_unused]] std::optional<Held> &value) {
    if (failure)
        return ::qb::pg::Reply<T>::failure(resumed_error(alive, std::move(*failure)));
    if constexpr (std::is_void_v<T>)
        return ::qb::pg::Reply<void>::success();
    else
        return ::qb::pg::Reply<T>::success(std::move(*value));
}

/**
 * @brief Shared implementation: BEGIN, the body, then what the server said of THIS block decides (Huly QB-1283).
 * @details The unit's BEGIN arms the record of the block it opens (block_watch); every decision after the body, after
 *          a failed COMMIT, after an abort is taken at a sync point -- every statement queued before it has had its
 *          ReadyForQuery -- on that record, never on the connection's status when this coroutine happens to run: a
 *          COMMIT that ran and failed left the session idle, and another unit may have begun its own block since.
 */
template <typename T, typename F>
QBM_PGSQL_OUT_OF_FRAME qb::io::async::task<::qb::pg::Reply<T>>
with_transaction_impl(Transaction &tr, F &&f, transaction_mode mode) {
    // Fail FAST on a nested transaction: PostgreSQL has one transaction per session, so a second
    // BEGIN while already in a block warns 25001 and flattens the nesting — the inner scope's
    // COMMIT/ROLLBACK would end the OUTER transaction and the other scope's writes would run
    // outside any transaction (silent lost isolation). Reject it loudly; use SAVEPOINTs to nest.
    // Nor while a BEGIN of a unit or of the streams is queued and not answered: it opens a block this unit would land in
    // -- its BEGIN, its mode and its statement timeout, run in the other's block before it is refused (Huly QB-1283).
    if (tr.in_transaction() || tr.block_begin_queued())
        co_return ::qb::pg::Reply<T>::failure(nested_transaction_error());
    using held_type = std::conditional_t<std::is_void_v<T>, bool, T>;
    block_owner                    owner{unit_watch(), tr.liveness_(liveness_key{})};
    block_watch                   &watch   = *owner.watch;
    const std::uint64_t            session = tr.sessions_ended_now(); // the unit's own session: the one its BEGIN goes on
    std::optional<error::db_error> failure;                           // what the unit answers where it fails: one answer, at its end
    std::optional<held_type>       value;
    std::exception_ptr             thrown; // by the body, a transaction_abort apart (unit_aborts())

    const bool begun = co_await unit_begin(tr, mode, owner, failure);
    if (watch.not_opened) { // its BEGIN found a block open: another unit's, begun since the test above
        unit_fails(failure, nested_transaction_error);
        co_return ::qb::pg::detail::unit_answer<T>(owner.alive, failure, value);
    }
    if (!begun || owner.alive.finished()) { // its BEGIN failed, or its connection is gone: the body never runs
        if (watch.live())                   // its string opened the block, then failed (a SET LOCAL refused): ended by the rule
            co_await unit_rollback_at_sync_point(tr, owner);
        if (begun)
            unit_fails(failure, pg_not_connected_error);
        co_return ::qb::pg::detail::unit_answer<T>(owner.alive, failure, value);
    }

    try {
        if constexpr (std::is_void_v<T>) {
            co_await ::qb::pg::detail::unit_body(std::forward<F>(f), tr);
            value.emplace(true);
        } else {
            value.emplace(co_await ::qb::pg::detail::unit_body(std::forward<F>(f), tr));
        }
    } catch (::qb::pg::transaction_abort const &ab) {
        thrown = unit_aborts(failure, ab);
    } catch (...) {
        thrown = std::current_exception();
    }

    // Every statement queued before this point has had its ReadyForQuery (at once: nothing queued): the record says where.
    if (!owner.alive.alive() || !tr.idle_connection_())
        (void) co_await unit_sync_point(tr, owner.alive);
    if (failure || thrown) {
        // Never a ROLLBACK to a block a unit or a stream owns: another unit's may be open by now. Its own block, or one
        // plain SQL left open after the body ended it, is rolled back, as through 3.3.0.
        if (watch.live() || plain_block_open(tr, session, owner.alive.alive()))
            (void) co_await unit_rollback(tr, owner.alive);
        if (thrown)
            std::rethrow_exception(thrown);
    } else if (watch.state == block_watch::state_type::ended) { // the body ended the block itself: how is its outcome
        co_await unit_end_after_its_body_ended_the_block(tr, owner, session, failure);
    } else if (watch.state == block_watch::state_type::failed) { // a statement of the body failed and the body went on
        (void) co_await unit_rollback(tr, owner.alive);
        unit_fails(failure, failed_transaction_error);
    } else if (!co_await unit_commit(tr, owner.alive, failure)) {
        // Its COMMIT failed: the status of that COMMIT's ReadyForQuery decides. E -- the block open and failed, nobody
        // else can have begun --: ROLLBACK. I -- the server ended the block --: nothing is sent.
        co_await unit_rollback_at_sync_point(tr, owner);
    }
    co_return ::qb::pg::detail::unit_answer<T>(owner.alive, failure, value);
}

/// A body given as const is called as const. The parameter itself has no const so it can move into the frame.
/// A function given by name stays a function reference.
template <typename F>
using frame_body_t = std::remove_cv_t<qb::detail::owned_callable_t<F>>;

enum class body_refusal { none, name, polymorphic, crtp, alignment, construction };

/// Check the name first so that a refused name gets only the framework's diagnostic. A moved base would lose
/// the derived part too. The frame allocator guarantees kAlign and the coroutine performs two initialisations.
/// Its parameter is copy-initialised from to_own and the frame constructs its body from that parameter as an rvalue.
template <typename F>
consteval body_refusal
refusal_of_body() {
    using Body = frame_body_t<F>;
    if constexpr (!qb::detail::ownable_callable<F, Transaction &>)
        return body_refusal::name;
    else if constexpr (std::is_reference_v<Body> || qb::detail::is_reference_wrapper<Body>)
        return body_refusal::none;
    else if constexpr (!std::is_lvalue_reference_v<F> && !qb::detail::names_its_own_class<Body>)
        return body_refusal::polymorphic;
    else if constexpr (!std::is_lvalue_reference_v<F> && qb::detail::is_crtp_base<Body>)
        return body_refusal::crtp;
    else if constexpr (alignof(Body) > qb::io::async::detail::CoroutineFrameAllocator::kAlign)
        return body_refusal::alignment;
    else if constexpr (!std::is_convertible_v<decltype(qb::detail::to_own<F>(std::declval<F &>())), Body>
                       || !std::is_constructible_v<Body, Body>)
        return body_refusal::construction;
    else
        return body_refusal::none;
}

/// The connection that `tr` is, or is an object of. Read when the unit is made: the object a callback receives ends with its
/// statement, before the lazy unit runs (Huly QB-1406).
[[nodiscard]] inline Transaction &
connection_of(Transaction &tr) noexcept {
    auto *node = &tr;
    while (auto *const above = node->parent())
        node = above;
    return *node;
}

/// The connection a unit is made on, and its liveness, held from then on: a unit first awaited after the connection's
/// destruction reads nothing of it (Huly QB-1439).
class unit_connection {
public:
    explicit unit_connection(Transaction &tr)
        : _root(connection_of(tr))
        , _alive(_root.liveness_(liveness_key{})) {}

    [[nodiscard]] bool
    gone() const noexcept {
        return _alive.finished();
    }
    [[nodiscard]] Transaction &
    root() const noexcept {
        return _root;
    }

private:
    Transaction &_root;
    liveness     _alive;
};

/// The lazy unit owns its body before it can suspend. A temporary moves into the parameter and then into
/// the frame. A name costs one copy and one move. The frame outlives the body's coroutine, which can read
/// the body's captures on each resumption. Forwarding restores the original qualification and value category.
template <typename T, typename F>
qb::io::async::task<::qb::pg::Reply<T>>
with_transaction_owned(unit_connection on, frame_body_t<F> body, transaction_mode mode) {
    if (on.gone()) // it answers what a unit whose connection is destroyed at its BEGIN does
        co_return ::qb::pg::Reply<T>::failure(pg_not_connected_error());
    co_return co_await ::qb::pg::detail::with_transaction_impl<T>(on.root(), std::forward<F>(body), mode);
}

/// Only instantiate the coroutine for a body it can take. Otherwise a failed initialisation would hide the remedy.
template <typename F>
qb::io::async::task<::qb::pg::Reply<pg_with_transaction_value_t<F>>>
make_unit(Transaction &tr, F &&f, transaction_mode mode) {
    constexpr auto refusal = refusal_of_body<F>();
    static_assert(qb::detail::owns_callable<F, Transaction &>::value);
    static_assert(refusal != body_refusal::polymorphic,
                  "with_transaction cannot move a polymorphic body that is not final through a possible base reference. "
                  "Name it and give std::ref(name), keeping it alive until the unit has ended, or declare the class final");
    static_assert(refusal != body_refusal::crtp,
                  "with_transaction cannot move a CRTP base without losing the derived object. "
                  "Name it and give std::ref(name), keeping it alive until the unit has ended, or pass the final derived class");
    static_assert(refusal != body_refusal::alignment, "with_transaction cannot align this body in its coroutine frame. "
                                                      "Give std::ref(name) and keep the object alive until the unit has ended");
    static_assert(refusal != body_refusal::construction, "with_transaction cannot copy or move this body into its coroutine frame. "
                                                         "Give std::ref(name) and keep the object alive until the unit has ended");
    if constexpr (refusal == body_refusal::none)
        return ::qb::pg::detail::with_transaction_owned<pg_with_transaction_value_t<F>, F>(unit_connection{tr}, qb::detail::to_own<F>(f), mode);
}

#undef QBM_PGSQL_OUT_OF_FRAME

} // namespace qb::pg::detail

namespace qb::pg {

/**
 * @brief Run a coroutine body inside a single SQL transaction (BEGIN → body → COMMIT).
 *
 * On success the body’s `task<T>` result is wrapped in `Reply<T>::success`. Every decision is taken on the record of
 * the block ITS BEGIN opened, once every statement queued before has had its ReadyForQuery: open and sound, COMMIT;
 * open and failed, or `transaction_abort` / an exception from the body, ROLLBACK; ended by the body, nothing is sent for
 * it and its value is the success unless the block ended against the statement meant to end it; a failed COMMIT is
 * followed by ROLLBACK only when its ReadyForQuery left the block open (`E`). A frame destroyed leaves its block to the
 * rule of an abandoned block (readme/transaction.md, "One connection, one block"). Refused at its entry -- nothing sent
 * -- while a block is open or a BEGIN of a unit or of the streams is queued (Huly QB-1283).
 *
 * A connection has one transaction: statements another coroutine sends on it while the unit runs are inside the unit's
 * block, and a COMMIT, a ROLLBACK or a BEGIN sent from anywhere on it ends or opens the block for everyone. A unit ends
 * the block open on its own session at the moment it ends: one plain SQL left open there -- the body's `COMMIT; BEGIN`,
 * or another coroutine's begin() after the body ended the unit's own block -- is ended by what the unit answers: COMMIT
 * when it answers success (that COMMIT's failure is the unit's), ROLLBACK when it answers a failure; a COMMIT the body
 * sent itself stands. Two coroutines must not interleave blocks on one connection. On a session it did not begin in --
 * its link lost, the connection connected again -- its END sends nothing. Its BODY holds the connection's own handle: a
 * statement it sends after the loss goes on the connection's next session like any statement of the connection --
 * outside the unit, committed alone or inside whatever block is open there; a block it opens there is left open, ended
 * by no unit. The first statement the body sent on the lost link was answered with the loss: a body that reads its
 * replies stops there. The unit's own failure is the loss, unless its body throws: a `transaction_abort` gives its own
 * error -- the refusal every statement gets, once the connection is destroyed --, any other exception goes on to the caller. A block a stream
 * or another unit opened is its owner's, never ended here; and no unit's BEGIN enters a block it did not open: where one is open at its turn,
 * the unit is refused, nothing sent. A unit that must be isolated has a connection of its own; `COMMIT AND CHAIN` commits and goes on inside
 * the unit.
 *
 * If an awaited `execute` / `query` returns `!ok()`, throw `transaction_abort{reply.error()}`
 * so the scope rolls back and you get a failed `Reply` instead of attempting `COMMIT` on an
 * aborted transaction.
 *
 * @param tr The connection (`tcp::database&`, etc.), or an object of it, such as the `Transaction&` a callback receives:
 *           the unit runs on the connection, found when the unit is made, and `tr` may end before the unit runs (Huly
 *           QB-1406). It is no nested unit: in an open block it is refused all the same. The connection itself may be
 *           destroyed while the unit waits. A unit that waits on the server then, its session live -- for its BEGIN,
 *           a statement of its body or its COMMIT, sent or queued -- is never resumed and answers nothing: the
 *           destruction discards what is queued, runs none of its callbacks and resumes no coroutine that awaits one
 *           (`disconnect()` first when the unit must answer). Resumed after the destruction is only a unit that an
 *           answer or the session's end had handed to the scheduler before it: that one touches nothing of the
 *           connection and answers the refusal -- or, its COMMIT in flight when the session ended, that its outcome
 *           is unknown; its COMMIT answered, that answer. A unit first awaited after the destruction answers the refusal,
 *           and its body is never called (Huly QB-1439).
 * @param f A callable returning `qb::io::async::task<T>` or `task<void>` when called with the connection. The unit owns its
 *          body by the statement rule. A temporary is moved in and a name is copied when the unit is made.
 *          The call propagates any exception from the copy or move. A name whose copy may not be the same
 *          callable does not compile, and the message says what to write. Use `std::move(callback)` or
 *          `std::ref(callback)` for a type that does not copy, a `std::function`, a `mutable` lambda with a capture
 *          or an object whose call operator is not const. Use `std::ref(callback)` for a polymorphic class that
 *          is not `final`, a CRTP base or a class that shares itself. The unit also refuses a moved polymorphic
 *          class that is not `final`, a moved CRTP base and a body its frame cannot align, copy or move.
 *          Keep a shared body and what it reads alive until the unit has ended. A view into an owned body
 *          expires with the unit.
 */
template <detail::pg_with_transaction_fn F>
[[nodiscard]] inline qb::io::async::task<Reply<detail::pg_with_transaction_value_t<F>>>
with_transaction(detail::Transaction &tr, F &&f) {
    return detail::make_unit(tr, std::forward<F>(f), transaction_mode{});
}

/**
 * @brief Same as `with_transaction(tr, f)` but opens the block with `BEGIN` using @p mode
 *        (isolation, read-only, deferrable).
 */
template <detail::pg_with_transaction_fn F>
[[nodiscard]] inline qb::io::async::task<Reply<detail::pg_with_transaction_value_t<F>>>
with_transaction(detail::Transaction &tr, transaction_mode mode, F &&f) {
    return detail::make_unit(tr, std::forward<F>(f), mode);
}

} // namespace qb::pg
