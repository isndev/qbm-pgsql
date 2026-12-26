/**
 * @file transaction.cpp
 * @brief Implementation of PostgreSQL transaction management
 *
 * This file contains the implementation of the Transaction class methods for
 * managing PostgreSQL database transactions. It implements the core functionality for:
 *
 * - Transaction state management
 * - Query and sub-transaction queuing
 * - Command execution
 * - Result handling and error reporting
 * - Asynchronous operation coordination
 *
 * The implementation supports PostgreSQL's transaction features including
 * nested transactions via savepoints and reusable prepared statements.
 *
 * @see qb::pg::detail::Transaction
 * @see qb::pg::detail::ISqlQuery
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include <algorithm>
#include <memory>
#include <optional>
#include <queue>
#include <string_view>
#include <utility>

#include "./transaction.h"
// The Transaction template bodies used to live in transaction.inl and were pulled in
// here directly. They now sit at the tail of commands.h -- the header that closes the
// declaration cycle -- so this TU reaches them through it. Not interchangeable with
// transaction.h: that one only declares Transaction.
#include "./commands.h"

namespace qb::pg::detail {

Transaction::Transaction(Transaction *parent, bool ends_quietly)
    : _parent(parent)
    , _query_storage(parent->_query_storage)
    , _error{no_error()}
    , _ends_quietly(ends_quietly) {}

Transaction::Transaction(PreparedQueryStorage &storage)
    : _parent(nullptr)
    , _query_storage(storage)
    , _error{no_error_yet}
    , _error_kept(std::make_unique<std::optional<error::db_error>>()) {}

Transaction::~Transaction() {
    if (_awaited) [[unlikely]]
        end_frames_();
    // Discard the queues in place. A pop would run callbacks and build a block's closing query (Huly QB-1284).
}

void
Transaction::on_before_pop() {}

void
Transaction::result(bool value) {
    _result = value;
    if (!value)
        note_failure_();
    else if (_parent == nullptr)
        hook_forget_found_cause(hook_key{}); // the root's result made true: its found cause goes with the failure (QB-1283)
}

void
Transaction::note_failure_() noexcept {
    note_failure_(_error);
}

void
Transaction::note_failure_up_(error::db_error const &why) noexcept {
    for (auto *node = this; node != nullptr; node = node->_parent) {
        node->note_failure_(why);
        if (node->hook_recovers(hook_key{}))
            break;
    }
}

bool
Transaction::holds_no_cause_() const noexcept {
    return !has_error() && std::string_view{_error.what()} == std::string_view{no_error_yet};
}

void
Transaction::note_failure_(error::db_error const &why) noexcept {
    hook_failed(hook_key{});
    // A node below the root keeps why it failed -- the first cause, as its frames do: its await(), a fluent .error()
    // chained on it, and its parent at its pop read it (QB-1283). The root's error() is the connection's word.
    if (_parent != nullptr && &why != &_error && holds_no_cause_())
        _error = copy_error(why);
    if (_parent == nullptr)
        hook_keep_found_cause(why, hook_key{}); // the root: the first cause since its result was made true, beside error() (QB-1283)
    Transaction *root = this;
    while (root->_parent != nullptr)
        root = root->_parent;
    auto **const head = root->hook_await_frames(hook_key{});
    if (head == nullptr)
        return;
    for (auto *frame = *head; frame != nullptr; frame = frame->prev)
        if (frame->node == this && !frame->failed) { // the first failure of the window, its cause, is kept
            frame->failed = true;
            frame->error  = copy_error(why);
        }
}

void
Transaction::end_frames_() noexcept {
    Transaction *root = this;
    while (root->_parent != nullptr)
        root = root->_parent;
    auto **link = root->hook_await_frames(hook_key{}); // null once the connection's destruction began: its frames are told already
    if (link == nullptr)
        return;
    await_frame *outer = nullptr;
    while (*link != nullptr) {
        auto *const frame = *link;
        if (frame->node != this) {
            link = &frame->prev;
            continue;
        }
        if (!frame->failed && !_result) {
            frame->failed = true;
            // The waits unwind inside out. Link just those that share the final failure (Huly QB-1284).
            if (outer)
                outer->prev = frame;
            outer = frame;
        }
        frame->gone = await_frame::gone_t::node_completed;
        *link       = frame->prev;
    }
    if (outer)
        outer->error.emplace(std::move(_error));
}

bool
Transaction::result() const {
    return _result;
}

void
Transaction::fail(error::db_error const &err) {
    _result = false;
    for (auto *node = this; node; node = node->_parent) {
        auto copy = copy_error(err);
        node->keep_error_(); // on the connection's root: the owner's word, put back at the session's end (keep_error_())
        node->_error    = std::move(copy);
        node->_reported = false; // a new word: no await() reported it
    }
    note_failure_up_(err); // every node it fails -- a block's abort mark --, before what it refuses is told
}

Transaction::error_snapshot
Transaction::snapshot_error_chain() {
    error_snapshot prior;
    for (auto *node = this; node; node = node->_parent)
        if (!node->_result || node->has_error())
            prior.emplace_back(node, node->_error);
    return prior;
}

void
Transaction::restore_error_chain(error_snapshot prior) noexcept {
    for (auto *node = this; node; node = node->_parent)
        node->_error = detail::copy_error(detail::no_error());
    for (auto &[node, err] : prior)
        node->_error = std::move(err);
}

Transaction *
Transaction::parent() const {
    return _parent;
}

namespace {

/// A std::queue takes nothing back from its end: its container does.
struct container_of : std::queue<std::unique_ptr<Transaction>> {
    static container_type &
    get(std::queue<std::unique_ptr<Transaction>> &queue) noexcept {
        return queue.*(&container_of::c);
    }
};

} // namespace

ended_callables *
Transaction::ended_() noexcept {
    Transaction *root = this;
    while (root->_parent != nullptr)
        root = root->_parent;
    return root->hook_ended(hook_key{});
}

void
Transaction::leave_frames_() noexcept {
    if (_awaited) [[unlikely]]
        end_frames_();
    for (auto const &sub : container_of::get(_sub_commands))
        if (sub)
            sub->leave_frames_();
}

void
Transaction::let_go_(std::unique_ptr<Transaction> node) noexcept {
    if (!node || node->ends_quietly_())
        return;
    auto *const ended = ended_();
    if (ended == nullptr)
        return;
    // It outlives the nodes above it: an await() on it is told now, and it names no parent any more. So with what it keeps.
    for (auto *const left : {node.get(), node->hook_kept(hook_key{})})
        if (left != nullptr) {
            left->leave_frames_();
            left->_parent = nullptr;
        }
    ended->take(*node.release());
}

void
Transaction::push_transaction(std::unique_ptr<Transaction> cmd) {
    Transaction *const first = cmd.get();
    // Every callback API queues through this method. Match the coroutine
    // overloads' closed-handle contract before a command can enter the
    // queue or leave bytes in an output buffer that reconnect will clear.
    if (!is_connection_usable()) [[unlikely]]
        return refuse_pushed_(std::move(cmd), nullptr);
    try {
        _sub_commands.push(std::move(cmd));
        on_new_command(); // last: what ended in it may have ended the connection
    } catch (...) {
        push_threw_(first, std::move(cmd), nullptr);
    }
}

QB_NOINLINE QB_COLD void
Transaction::push_threw_(Transaction *first, std::unique_ptr<Transaction> opening, std::unique_ptr<Transaction> closing) {
    const queuing_call under{*this};
    const bool         goes_on = take_back_(first, opening, closing);
    let_go_(std::move(opening));
    let_go_(std::move(closing));
    if (!goes_on)
        throw;
}

QB_NOINLINE QB_COLD bool
Transaction::take_back_(Transaction *first, std::unique_ptr<Transaction> &opening, std::unique_ptr<Transaction> &closing) noexcept {
    const bool dispatched = opening == nullptr; // else the queue could not grow, or the handle was closed
    if (dispatched) {
        // Behind it, what an error callback queued in that dispatch; none, if that callback ended the session.
        auto      &queued = container_of::get(_sub_commands);
        auto const at     = std::find_if(queued.begin(), queued.end(), [first](auto const &node) { return node.get() == first; });
        if (at != queued.end() && hook_take_back(first, hook_key{})) {
            const bool block = first->hook_closer(hook_key{}) != nullptr;
            opening          = std::move(at[0]);
            if (block)
                closing = std::move(at[1]);
            queued.erase(at, at + (block ? 2 : 1));
        }
    }
    const bool taken_back = opening != nullptr;
    if (taken_back)
        opening->discard_();
    return dispatched && hook_go_on(hook_key{}) && !taken_back;
}

void
Transaction::refuse_push_(Transaction &node, error::connection_error const &err) {
    for (auto *up = this; up; up = up->_parent) {
        auto copy = err;
        up->keep_error_(); // as fail(): a refused push is the callback's, not the connection's word
        up->_result   = false;
        up->_error    = std::move(copy);
        up->_reported = false;
        up->note_failure_();
    }
    node.fail_all_pending(err);
    node.hook_drained(hook_key{});
}

QB_NOINLINE QB_COLD void
Transaction::refuse_pushed_(std::unique_ptr<Transaction> opening, std::unique_ptr<Transaction> closing) {
    const queuing_call            under{*this};
    const leaving_node            first{*this, std::move(opening)};
    const leaving_node            second{*this, std::move(closing)};
    const error::connection_error err = pg_not_connected_error(); // the one writer of that refusal
    try {
        refuse_push_(*first.node, err);
        if (second.node)
            refuse_push_(*second.node, err);
    } catch (...) {
        first.node->discard_();
        throw;
    }
}

void
Transaction::push_block_(std::unique_ptr<Transaction> opening, std::unique_ptr<Transaction> closing) {
    Transaction *const first = opening.get();
    if (!is_connection_usable()) [[unlikely]]
        return refuse_pushed_(std::move(opening), std::move(closing));
    try {
        auto &queued = container_of::get(_sub_commands);
        queued.push_back(std::move(opening));
        try {
            queued.push_back(std::move(closing));
        } catch (...) {
            opening = std::move(queued.back());
            queued.pop_back();
            throw;
        }
        on_new_command(); // last, as push_transaction()'s
    } catch (...) {
        push_threw_(first, std::move(opening), std::move(closing));
    }
}

std::unique_ptr<Transaction>
Transaction::pop_transaction() {
    auto ret = std::move(_sub_commands.front());
    _sub_commands.pop();
    try {
        ret->on_before_pop();
        if (!ret->_result && !ret->holds_no_cause_())
            note_failure_up_(ret->_error); // why the child failed, before this node hears that it did (QB-1283)
        on_sub_command_status(ret->_result);
    } catch (...) {
        let_go_(std::move(ret));
        throw;
    }
    return ret;
}

Transaction *
Transaction::next_transaction() {
    return _sub_commands.empty() ? nullptr : _sub_commands.front().get();
}

void
Transaction::push_query(std::unique_ptr<ISqlQuery> qry) {
    _queries.push(std::move(qry));
}

ISqlQuery *
Transaction::next_query() {
    return _queries.empty() ? nullptr : _queries.front().get();
}

std::unique_ptr<ISqlQuery>
Transaction::pop_query() {
    auto ret = std::move(_queries.front());
    _queries.pop();
    return ret;
}

void
Transaction::fail_all_pending(error::db_error const &err, drained_query_observer *observer) {
    _result = false;
    if (_parent != nullptr) {
        _error    = copy_error(err); // a node the drain fails carries its error: a fluent `.error()` chained on it reads it (QB-1283)
        _reported = false;
    }
    note_failure_(); // on the root, the connection's word -- the loss, the FATAL, the client's end -- written before
    tell_queued_(err, observer);
    // A closing node's kept block or savepoint: what was queued on it meanwhile is told this drain's error, as every
    // other statement of the drain is (QB-1283).
    if (auto *const kept_node = hook_kept(hook_key{}))
        kept_node->fail_queued(err, observer);
}

void
Transaction::on_sub_command_failed(error::db_error const &why) {
    note_failure_up_(why); // every node it fails, a block's and the connection's alike: the failing statement's error
    on_sub_command_status(false);
}

void
Transaction::query_failed(error::db_error const &why) {
    _result = false;
    note_failure_(why);
    if (_parent != nullptr)
        _parent->note_failure_up_(why); // every node it fails, before any callback of the user runs (QB-1283)
}

void
Transaction::tell_kept_(Transaction *kept, bool savepoint) {
    if (kept == nullptr || discarded_()) // ~Database: none of the destroyed connection's callbacks runs
        return;
    Transaction *root = this;
    while (root->_parent != nullptr)
        root = root->_parent;
    // A savepoint's ROLLBACK TO rolls the savepoint back and the block goes on: never "the block has ended".
    try {
        kept->fail_queued(
            [kept, savepoint] {
                return error::client_error{
                    std::string{
                        savepoint ? "not sent: the savepoint it was queued in was rolled back -- "
                                  : "not sent: the block it was queued in has ended, rolled back -- "
                    }
                    + kept->error().what()
                };
            },
            root->hook_refusal_observer(hook_key{}));
    } catch (std::bad_alloc const &) {
        kept->fail_queued(refused_memory(), root->hook_refusal_observer(hook_key{}));
    }
}

void
Transaction::tell_queued_(error::db_error const &why, drained_query_observer *observer) {
    // Swap the queues out before draining so an on_error callback that enqueues
    // new work (or otherwise mutates this node) cannot make the loops re-enter
    // or invalidate their own iteration.
    // Where the two queues to swap with cannot be made -- libstdc++ allocates for an empty one -- the work is told where it
    // stands, as many as there are now; a callback that runs the loop may have told the rest. Left through here, nobody was
    // told, and the next session sent it all (QB-1283).
    struct swapped_out {
        std::queue<std::unique_ptr<ISqlQuery>>   queries;
        std::queue<std::unique_ptr<Transaction>> subs;
    };
    std::optional<swapped_out> out;
    auto                       queries_left = _queries.size();
    auto                       subs_left    = _sub_commands.size();
    try {
        out.emplace();
        out->queries.swap(_queries);
        out->subs.swap(_sub_commands);
    } catch (std::bad_alloc const &) {
    }
    auto &queries = out ? out->queries : _queries;
    auto &subs    = out ? out->subs : _sub_commands;
    for (; queries_left != 0 && !queries.empty(); --queries_left) {
        auto q = std::move(queries.front());
        queries.pop();
        if (q) {
            if (observer)
                observer->on_drained_query(*q, why);
            try {
                q->on_error(why);
            } catch (std::exception const &thrown) { // a failing user error-callback must not abort the drain: logged
                QB_LOG_WARN("[pgsql] the error callback of a drained query threw: " << thrown.what());
            } catch (...) {
                QB_LOG_WARN("[pgsql] the error callback of a drained query threw a non-std exception");
            }
        }
    }
    for (; subs_left != 0 && !subs.empty(); --subs_left) {
        const leaving_node sub{*this, std::move(subs.front())};
        subs.pop();
        if (sub.node) {
            sub.node->fail_all_pending(why, observer);
            if (observer)
                observer->hook_drained_node(hook_key{});
            sub.node->hook_drained(hook_key{});
        }
    }
}

void
Transaction::fail_queued(error::db_error const &why, drained_query_observer *observer) {
    // As the drain does; what a callback queues here meanwhile is failed in turn -- never sent, never left without an
    // outcome.
    // A callback told "not sent" that queues on this node again is told again at once, for as long as it does: never
    // sent, never left without an outcome -- and logged once past a bound of generations.
    constexpr unsigned warn_after = 1000;
    unsigned           generation = 0;
    while (!_queries.empty() || !_sub_commands.empty()) {
        if (++generation == warn_after) [[unlikely]]
            QB_LOG_WARN("[pgsql] a callback told \"not sent\" queued on the same failed node " << warn_after
                                                                                               << " times: queue on the connection instead");
        tell_queued_(why, observer);
    }
}

bool
Transaction::told_() const noexcept {
    // A statement's node calls itself failed on its own result and has no closing node; its query leaves it answered. A
    // fluent node -- its callback runs as it goes, and reads an error --, a block, its end: none of them.
    return _queries.empty() && hook_failed_block(hook_key{}) && hook_closer(hook_key{}) == nullptr
           && (_sub_commands.empty() || (_sub_commands.size() == 1 && _sub_commands.front() && _sub_commands.front()->told_()));
}

void
Transaction::drop_told_(drained_query_observer *observer) {
    const leaving_node told{*this, std::move(_sub_commands.front())};
    _sub_commands.pop();
    told.node->fail_all_pending(_error, observer); // nobody hears it: no callback, no query, no node kept under it
    if (observer)
        observer->hook_drained_node(hook_key{});
}

void
Transaction::on_sub_command_status(bool status) {
    _result &= status;
    if (!status)
        note_failure_();
    if (_parent) {
        _parent->on_sub_command_status(status);
    }
}

void
Transaction::on_new_command() {}

void
Transaction::on_new_row_description(row_description_type &&) {}

void
Transaction::on_new_data_row(row_data &&) {}

void
Transaction::on_command_complete(const std::string &tag) {
    _results.set_command_tag(tag);
}

void
Transaction::on_subscription_changed(subscription_change change, std::string_view channel) {
    if (_parent)
        _parent->on_subscription_changed(change, channel);
}

bool
Transaction::has_error() const {
    return _error.sqlstate != sqlstate::unknown_code;
}

error::db_error const &
Transaction::error() const {
    return _error;
}

result_impl &
Transaction::results() {
    return _results;
}

Transaction::status
Transaction::await() {
    // `push_transaction` → `on_new_command` → `process_if_query_ready` can finish the whole
    // operation (including errors) synchronously before `execute()`/`prepare()` returns.
    // If we always reset `_result`/`_error` here, `await()` reports success for a statement that failed before it
    // began (prepared-statement client validation, a refusal) -- and its callback may have queued more work since.
    // A failure found at entry is snapshotted before resetting: one written by the program's own call this await() is
    // chained on -- the statement it covers, refused as execute() queued it -- whatever is queued; any other when nothing
    // is, as 3.3.0: an await() reports its own work, never an earlier operation's (QB-1283).
    if (_parent == nullptr)
        results() = {};
    // Decided on the CONNECTION, whatever node awaits (Huly QB-1283). Under a completion callback or a read-dispatch
    // handler of its own connection nothing is sent or read: work found queued here could never leave -- refused at
    // once, cancelling nothing.
    Transaction *root = this;
    while (root->_parent != nullptr)
        root = root->_parent;
    if (char const *why = root->hook_refuses_await(hook_key{}); why && !(_sub_commands.empty() && _queries.empty())) [[unlikely]]
        return status{result_impl{}, error::db_error{error::client_error{why}}, false};
    // An await() NEVER changes a node's state below the root: a block's result is its accumulated outcome, which its
    // COMMIT / ROLLBACK, its fluent nodes and the queue read -- its status is its record, else that state (QB-1283).
    // On the ROOT, what it leaves in error() and the result: owned (calling_back(): a drain, a hook or a callback while
    // the connection is not ready) -- as found; a session ended under it -- the connection's word at return; a session
    // begun under it -- error() as the connection left it, neutral at ready; made while the connection is not ready --
    // error() and the word kept beside it as found (the connection's word, which disconnect() and every "once down"
    // reading read), the result reset; otherwise the neutral baseline, as in 3.3.0.
    const bool                     is_root        = _parent == nullptr;
    const bool                     owned          = root->hook_calling_back(hook_key{});
    const bool                     not_ready      = !owned && !root->hook_connection_ready(hook_key{});
    const bool                     found_result   = _result;
    const std::uint64_t            sessions_ended = root->hook_sessions_ended(hook_key{});
    const std::uint64_t            sessions_begun = root->hook_sessions_begun(hook_key{});
    std::optional<error::db_error> found_error;
    if (owned || not_ready)
        found_error = _error;
    else if (is_root)
        _error_kept->reset();

    // Found at entry: a failure no await() has reported yet -- with error()'s text, or, when error() holds no cause (a
    // throw leaves the connection no word), with the first cause that reached the root (QB-1283).
    const bool                     empty_at_entry = _sub_commands.empty() && _queries.empty();
    const bool                     pre_success    = _result && (_error.sqlstate == sqlstate::unknown_code || _reported);
    std::optional<error::db_error> pre_failure_error;
    std::optional<error::db_error> found_cause;
    if (is_root) {
        if (auto const *const kept_cause = hook_found_cause(hook_key{}))
            found_cause = *kept_cause;
    }
    if ((empty_at_entry || (is_root && !_result && hook_failed_in_call(hook_key{}))) && !pre_success) // its own call's: whatever is queued
        pre_failure_error = is_root && holds_no_cause_() && found_cause ? *found_cause : _error;

    if (is_root) {
        _error  = error::db_error{no_error_yet};
        _result = true;
        hook_forget_found_cause(hook_key{});
    }

    // The record of its own window: linked on the root while it pumps, the first failure written on this node meanwhile
    // is recorded in it at that moment (note_failure_()); what resets the shared state afterwards in the same loop turn
    // -- a link's install, the session's start, a nested await()'s exit -- does not touch it. No allocation (QB-1283).
    await_frame   frame;
    await_frame **head = root->hook_await_frames(hook_key{});
    frame.node         = this;
    if (head != nullptr) {
        frame.prev = *head;
        *head      = &frame;
        _awaited   = true;
    }
    // A node below the root that has already failed: its cause is the first failure of this window too -- what follows
    // (its skipped statements told "not sent") is the consequence (QB-1283).
    if (!is_root && !_result && !holds_no_cause_()) [[unlikely]] {
        frame.failed = true;
        frame.error  = copy_error(_error);
    }
    struct unlink {
        await_frame **head;
        await_frame  *frame;
        ~unlink() {
            if (head != nullptr && frame->gone == await_frame::gone_t::no) // a destroyed root is never written
                *head = frame->prev;
        }
    } const unlink_frame{head, &frame};

    // Drive libev with `listener::current.run(EVRUN_ONCE)` — not `async::run_once()`:
    // fluent `.await()` may run from inside a coroutine body (under `run_ready()`);
    // `async::*` entry points reject that nesting to prevent re-entrant blocking pumps.
    // What it waits on may be destroyed in a turn -- the connection by a hook the texts allow to destroy it, a block's
    // node by its own completion --: the frame says so, tested after EACH turn before this node or the root is read
    // again, and the await() returns at once, touching neither (QB-1283).
    while (!_sub_commands.empty() || !_queries.empty()) {
        qb::io::async::listener::current.run(EVRUN_ONCE);
        if (frame.gone == await_frame::gone_t::connection_destroyed) [[unlikely]]
            return status{result_impl{}, error::db_error{error::client_error{"the connection was destroyed while this await() waited"}}, false};
        if (frame.gone == await_frame::gone_t::node_completed) [[unlikely]]
            return frame.failed ? status{result_impl{}, frame.take_failure(), false}
                                : status{result_impl{}, error::db_error{no_error_yet}, true};
    }

    // The status: a failure found at entry -- the first, the statement the await() covers --, else the failure recorded
    // in its window, else what the node holds -- never a success for a failure recorded on the awaiting node.
    // A block's status carries no rows: they are its callbacks'.
    status out = pre_failure_error ? status{is_root ? std::move(results()) : result_impl{}, std::move(*pre_failure_error), false}
                 : frame.failed    ? status{is_root ? std::move(results()) : result_impl{}, std::move(*frame.error), false}
                                   : status{is_root ? std::move(results()) : result_impl{}, _error, _result};
    if (!is_root)
        return out;

    const bool ended_under = root->hook_sessions_ended(hook_key{}) != sessions_ended;
    const bool began_under = root->hook_sessions_begun(hook_key{}) != sessions_begun;
    // The found cause goes with the result: put back with it as found (owned), forgotten wherever it is made true.
    if (owned) {
        _error  = std::move(*found_error);
        _result = found_result;
        hook_forget_found_cause(hook_key{});
        if (found_cause)
            hook_keep_found_cause(*found_cause, hook_key{});
    } else if (ended_under) {
        // The connection's word at return: the loss, the FATAL, the client's end -- or, a new attempt begun meanwhile,
        // that attempt's (install_link_(): from this link on, error() is its). Reported: the next empty await() succeeds.
        restore_error_();
        _result   = true;
        _reported = true;
    } else if (began_under) {
        // A session began while it waited: error() as the connection left it -- neutral at ready, whatever the
        // handshake failed --, never what was found before it (QB-1283).
        _result   = true;
        _reported = true;
    } else if (not_ready) {
        _error    = std::move(*found_error);
        _result   = true;
        _reported = true;
    } else {
        _error    = error::db_error{no_error_yet};
        _result   = true;
        _reported = false;
    }
    if (!owned)
        hook_forget_found_cause(hook_key{});
    return out;
}
} // namespace qb::pg::detail
