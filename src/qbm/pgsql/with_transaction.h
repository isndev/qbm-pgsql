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

#include <algorithm>
#include <concepts>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

#include <qb/io/async/coroutine.h>
#include <qb/system/cpu.h> // qb::scope_guard
#include <qb/utility/compat.h>

#include "./commands.h" // pg_not_connected_error(), begin_watched(), block_owner, sync_point()
#include "./common.h"
#include "./pg_reply.h"
#include "./transaction.h"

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

/// A transaction is in progress on the connection -- or another unit's BEGIN was answered first: not this unit's to run in.
inline error::db_error
nested_transaction_error() {
    return error::client_error{"with_transaction: connection already in a transaction block; nested transactions are not "
                               "supported (PostgreSQL flattens them, silently losing isolation) — use a SAVEPOINT instead"};
}

/// What a block its body ended itself is told: success when it ended by the statement the server accepted (a COMMIT, a
/// ROLLBACK, a PREPARE TRANSACTION: the body's own outcome); the failure when that statement was answered against it,
/// or the session ended first.
[[nodiscard]] inline std::optional<error::db_error>
body_ended_failure(block_watch const &watch) {
    using end_type = block_watch::end_type;
    if (watch.how == end_type::committed || watch.how == end_type::rolled_back || watch.how == end_type::prepared)
        return std::nullopt;
    if (watch.how == end_type::lost)
        return pg_not_connected_error();
    return watch.error ? *watch.error : failed_transaction_error();
}

/// A block open on the connection that no unit and no stream owns: one plain SQL opened -- a body's `COMMIT; BEGIN`, or
/// a statement of another coroutine on the same connection -- on the session `session` counts, the unit's own: a unit
/// sends nothing on a session it did not begin in (Huly QB-1283).
[[nodiscard]] inline bool
plain_block_open(Transaction const &tr, std::uint64_t session) noexcept {
    return tr.sessions_ended_now() == session && tr.in_transaction() && !tr.block_owned();
}

/**
 * @brief Shared implementation: BEGIN, the body, then what the server said of THIS block decides (Huly QB-1283).
 * @details The unit's BEGIN arms the record of the block it opens (block_watch); every decision after the body, after
 *          a failed COMMIT, after an abort is taken at a sync point -- every statement queued before it has had its
 *          ReadyForQuery -- on that record, never on the connection's status when this coroutine happens to run: a
 *          COMMIT that ran and failed left the session idle, and another unit may have begun its own block since.
 */
template <typename T, typename F>
qb::io::async::task<::qb::pg::Reply<T>>
with_transaction_impl(Transaction &tr, F &&f, transaction_mode mode) {
    // Fail FAST on a nested transaction: PostgreSQL has one transaction per session, so a second
    // BEGIN while already in a block warns 25001 and flattens the nesting — the inner scope's
    // COMMIT/ROLLBACK would end the OUTER transaction and the other scope's writes would run
    // outside any transaction (silent lost isolation). Reject it loudly; use SAVEPOINTs to nest.
    // Nor while another unit's BEGIN is queued and not answered yet: it opens a block this unit would land in -- its
    // BEGIN, with its mode and its statement timeout, run in the other's block before it is refused (Huly QB-1283).
    if (tr.in_transaction() || tr.block_begin_queued())
        co_return ::qb::pg::Reply<T>::failure(nested_transaction_error());
    block_owner         owner{std::make_shared<block_watch>()};
    block_watch        &watch   = *owner.watch;
    const std::uint64_t session = tr.sessions_ended_now(); // the unit's own session: the one its BEGIN goes on
    auto                b       = co_await begin_watched(tr, mode, owner.watch);
    if (watch.not_opened) // its BEGIN found a block open: another unit's, begun since the test above
        co_return ::qb::pg::Reply<T>::failure(nested_transaction_error());
    if (!b.ok()) {
        if (watch.live()) { // its string opened the block, then failed (a SET LOCAL refused): ended by the rule
            (void) co_await sync_point(tr);
            if (watch.live())
                (void) co_await tr.rollback();
        }
        co_return ::qb::pg::Reply<T>::failure(b.error());
    }

    enum class Catch : std::uint8_t { none, transaction_abort, rethrow };
    Catch                          which = Catch::none;
    std::optional<error::db_error> abort_err;
    std::exception_ptr             rethrow_ex;
    using held_type = std::conditional_t<std::is_void_v<T>, bool, T>;
    std::optional<held_type> value;

    // The body's frame, tracked while it runs: the statements it awaits on a session this unit did not begin in.
    struct unit_session {
        Transaction  *tr;
        std::uint64_t session;
    } const here{&tr, session};
    body_track track;
    track.ctx       = &here;
    track.elsewhere = [](void const *ctx) noexcept {
        auto const *u = static_cast<unit_session const *>(ctx);
        return u->tr->sessions_ended_now() != u->session;
    };
    auto untrack = qb::scope_guard([&track] {
        auto &tracks = body_tracks();
        tracks.erase(std::remove(tracks.begin(), tracks.end(), &track), tracks.end());
    });
    try {
        auto body = std::invoke(std::forward<F>(f), tr);
        if constexpr (requires { body.handle().address(); }) {
            track.frame = body.handle().address();
            body_tracks().push_back(&track);
        }
        if constexpr (std::is_void_v<T>) {
            co_await std::move(body);
            value.emplace(true);
        } else {
            value.emplace(co_await std::move(body));
        }
    } catch (::qb::pg::transaction_abort const &ab) {
        which     = Catch::transaction_abort;
        abort_err = ab.err;
    } catch (...) {
        which      = Catch::rethrow;
        rethrow_ex = std::current_exception();
    }
    auto succeed = [&value]() {
        if constexpr (std::is_void_v<T>) {
            (void) value; // a capture a void body does not read: clang -Wunused-lambda-capture
            return ::qb::pg::Reply<void>::success();
        } else
            return ::qb::pg::Reply<T>::success(std::move(*value));
    };

    // Every statement queued before this point has had its ReadyForQuery: the record says where THIS block stands.
    (void) co_await sync_point(tr);
    if (which != Catch::none) {
        // Never a ROLLBACK to a block a unit or a stream owns: another unit's may be open by now. Its own block, or one
        // plain SQL left open after the body ended it, is rolled back, as through 3.3.0.
        if (watch.live() || plain_block_open(tr, session))
            (void) co_await tr.rollback();
        if (which == Catch::transaction_abort)
            co_return ::qb::pg::Reply<T>::failure(std::move(*abort_err));
        std::rethrow_exception(rethrow_ex);
    }
    if (watch.state == block_watch::state_type::ended) { // the body ended the block itself: how it ended is its outcome
        auto failure = body_ended_failure(watch);
        // Its block went with its link, and its body went on: what the body sent after the loss went on the connection's
        // next session like any statement of the connection -- outside this unit, committed alone or inside a block open
        // there, which this unit does not end. Its failure says so, and how many statements its body awaited there --
        // those its own frame awaited; a coroutine it called or spawned is not counted --: nothing is sent or refused for
        // it (Huly QB-1283).
        if (failure && watch.how == block_watch::end_type::lost && track.sent_elsewhere > 0)
            failure = error::connection_error{
                std::string{failure->what()} + "; then its body awaited " + std::to_string(track.sent_elsewhere)
                + " statement(s) on the connection's next session -- run there outside this unit: committed alone, or inside "
                  "a block that may be left open there"
            };
        // A block open now that plain SQL opened on the unit's own session -- the body's `COMMIT; BEGIN`, or another
        // coroutine's -- is ended by what the unit answers, never left open: COMMIT when it answers success, as through
        // 3.3.0 a unit committed what was open when its body returned, and that COMMIT's failure is the unit's; ROLLBACK
        // when it answers a failure -- what the unit sends commits nothing of a failed unit; a COMMIT its body sent itself
        // stands. On a session it did not begin in, nothing is sent. A block a unit or a stream opened is its owner's.
        if (plain_block_open(tr, session)) {
            if (failure) {
                (void) co_await tr.rollback();
            } else if (auto c = co_await tr.commit(); !c.ok()) {
                (void) co_await sync_point(tr);
                if (plain_block_open(tr, session))
                    (void) co_await tr.rollback();
                failure = c.error();
            }
        }
        if (failure)
            co_return ::qb::pg::Reply<T>::failure(std::move(*failure));
        co_return succeed();
    }
    if (watch.state == block_watch::state_type::failed) { // a statement of the body failed and the body went on
        (void) co_await tr.rollback();
        co_return ::qb::pg::Reply<T>::failure(failed_transaction_error());
    }
    auto c = co_await tr.commit();
    if (c.ok())
        co_return succeed();
    // Its COMMIT failed: the status of that COMMIT's ReadyForQuery decides. E -- the block open and failed, nobody else
    // can have begun --: ROLLBACK. I -- the server ended the block --: nothing is sent.
    (void) co_await sync_point(tr);
    if (watch.live())
        (void) co_await tr.rollback();
    co_return ::qb::pg::Reply<T>::failure(c.error());
}

} // namespace qb::pg::detail

namespace qb::pg {

/**
 * @brief Run a coroutine body inside a single SQL transaction (BEGIN → body → COMMIT).
 *
 * On success the body’s `task<T>` result is wrapped in `Reply<T>::success`. Every decision is taken on the record of
 * the block ITS BEGIN opened, once every statement queued before has had its ReadyForQuery: open and sound, COMMIT;
 * open and failed, or `transaction_abort` / an exception from the body, ROLLBACK; ended by the body, nothing is sent for
 * it and its value is the success unless the block ended against the statement meant to end it; a failed COMMIT is
 * followed by ROLLBACK only when its ReadyForQuery left the block open (`E`). A frame destroyed while its block is open
 * leaves that block to the connection, which rolls it back by the same rule. Refused at its entry -- nothing sent --
 * while a block is open or another unit's BEGIN is queued (Huly QB-1283).
 *
 * A connection has one transaction: statements another coroutine sends on it while the unit runs are inside the unit's
 * block, and a COMMIT, a ROLLBACK or a BEGIN sent from anywhere on it ends or opens the block for everyone. A block
 * plain SQL left open on the unit's own session -- the body's `COMMIT; BEGIN; ...` -- is ended by what the unit answers:
 * COMMIT when it answers success (that COMMIT's failure is the unit's), ROLLBACK when it answers a failure; a COMMIT the
 * body sent itself stands. On a session it did not begin in -- its link lost and the connection connected again -- the
 * unit's END sends nothing. Its BODY holds the connection's own handle: a statement it sends after the loss goes on the
 * connection's next session like any statement of the connection -- outside the unit, committed alone or inside
 * whatever block is open there; a block it opens there is left open, ended by no unit. The first statement the body
 * sent on the lost link was answered with the loss: a body that reads its replies stops there. A body that went on is
 * told so: the unit's failure says how many statements its body awaited on the next session (those its own frame
 * awaited). A block a stream or another unit opened is its owner's, never ended here; and no unit's BEGIN enters a block
 * it did not open: where one is open at its turn, the unit is refused, nothing sent. A unit that must be isolated has a
 * connection of its own; `COMMIT AND CHAIN` commits and goes on inside the unit.
 *
 * If an awaited `execute` / `query` returns `!ok()`, throw `transaction_abort{reply.error()}`
 * so the scope rolls back and you get a failed `Reply` instead of attempting `COMMIT` on an
 * aborted transaction.
 *
 * @param tr Connection / transaction object (`tcp::database&`, etc.).
 * @param f Callable such that `f(tr)` returns `qb::io::async::task<T>` (or `task<void>`).
 */
template <detail::pg_with_transaction_fn F>
[[nodiscard]] inline qb::io::async::task<Reply<detail::pg_with_transaction_value_t<F>>>
with_transaction(detail::Transaction &tr, F &&f) {
    using T = detail::pg_with_transaction_value_t<F>;
    co_return co_await detail::with_transaction_impl<T>(tr, std::forward<F>(f), transaction_mode{});
}

/**
 * @brief Same as `with_transaction(tr, f)` but opens the block with `BEGIN` using @p mode
 *        (isolation, read-only, deferrable).
 */
template <detail::pg_with_transaction_fn F>
[[nodiscard]] inline qb::io::async::task<Reply<detail::pg_with_transaction_value_t<F>>>
with_transaction(detail::Transaction &tr, transaction_mode mode, F &&f) {
    using T = detail::pg_with_transaction_value_t<F>;
    co_return co_await detail::with_transaction_impl<T>(tr, std::forward<F>(f), mode);
}

} // namespace qb::pg
