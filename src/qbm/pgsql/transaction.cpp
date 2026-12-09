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
#include <memory>
#include <optional>
#include <utility>

#include "./transaction.h"
// The Transaction template bodies used to live in transaction.inl and were pulled in
// here directly. They now sit at the tail of commands.h -- the header that closes the
// declaration cycle -- so this TU reaches them through it. Not interchangeable with
// transaction.h: that one only declares Transaction.
#include "./commands.h"

namespace qb::pg::detail {

Transaction::Transaction(Transaction *parent) noexcept
    : _parent(parent)
    , _query_storage(parent->_query_storage)
    , _error{no_error_yet} {}

Transaction::Transaction(PreparedQueryStorage &storage) noexcept
    : _parent(nullptr)
    , _query_storage(storage)
    , _error{no_error_yet} {}

Transaction::~Transaction() {
    while (!_sub_commands.empty()) {
        pop_transaction();
    }
    while (!_queries.empty()) {
        pop_query();
    }
}

void
Transaction::on_before_pop() {}

void
Transaction::result(bool value) {
    _result = value;
}

bool
Transaction::result() const {
    return _result;
}

void
Transaction::fail(error::db_error const &err) {
    _result = false;
    for (auto *node = this; node; node = node->_parent) {
        node->keep_error_(); // on the connection's root: the owner's word, put back at the session's end (keep_error_())
        node->_error = err;
    }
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
Transaction::restore_error_chain(error_snapshot const &prior) {
    for (auto *node = this; node; node = node->_parent)
        node->_error = error::db_error{no_error_yet};
    for (auto const &[node, err] : prior)
        node->_error = err;
}

Transaction *
Transaction::parent() const {
    return _parent;
}

void
Transaction::push_transaction(std::unique_ptr<Transaction> cmd) {
    if (!is_connection_usable()) {
        // Every callback API queues through this method. Match the coroutine
        // overloads' closed-handle contract before a command can enter the
        // queue or leave bytes in an output buffer that reconnect will clear.
        const error::connection_error err{"connection is not established; query rejected (the handle is disconnected)"};
        for (auto *node = this; node; node = node->_parent) {
            node->keep_error_(); // as fail(): a refused push is the callback's, not the connection's word
            node->_result = false;
            node->_error  = err;
        }
        cmd->fail_all_pending(err);
        return;
    }
    _sub_commands.push(std::move(cmd));
    on_new_command();
}

std::unique_ptr<Transaction>
Transaction::pop_transaction() {
    auto ret = std::move(_sub_commands.front());
    _sub_commands.pop();
    ret->on_before_pop();
    on_sub_command_status(ret->_result);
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
    if (_parent != nullptr)
        _error = err; // a node the drain fails carries its error: a fluent `.error()` chained on it reads it (QB-1283)
    // Swap the queues out before draining so an on_error callback that enqueues
    // new work (or otherwise mutates this node) cannot make the loops re-enter
    // or invalidate their own iteration.
    std::queue<std::unique_ptr<ISqlQuery>>   queries;
    std::queue<std::unique_ptr<Transaction>> subs;
    queries.swap(_queries);
    subs.swap(_sub_commands);

    while (!queries.empty()) {
        auto q = std::move(queries.front());
        queries.pop();
        if (q) {
            if (observer)
                observer->on_drained_query(*q, err);
            try {
                q->on_error(err);
            } catch (...) {
                // A failing user error-callback must not abort the drain.
            }
        }
    }
    while (!subs.empty()) {
        auto sub = std::move(subs.front());
        subs.pop();
        if (sub) {
            sub->fail_all_pending(err, observer);
            if (observer)
                observer->on_drained_node(); // before `sub` goes: a fluent callback runs in its destructor
        }
    }
}

void
Transaction::on_sub_command_status(bool status) {
    _result &= status;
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
    // If we always reset `_result`/`_error` here, `await()` then sees an empty queue, runs
    // zero loop iterations, and incorrectly reports success (prepared-statement
    // client validation, etc.). When the queue is already empty at entry, snapshot outcome
    // before resetting if that snapshot is not a clean success.
    results() = {};
    // Decided on the CONNECTION, whatever node awaits (Huly QB-1283). Under a completion callback of its own connection
    // the queue does not advance: work found queued here could never leave -- refused at once. Owned -- the connection
    // calls back while not ready (a drain, a hook or a callback of it, calling_back()) --, this node's error() and
    // result are the connection's word and the drain's failure: kept as found, the word kept beside them included.
    // Otherwise the caller's own reading: the neutral baseline, as in 3.3.0.
    Transaction *root = this;
    while (root->_parent != nullptr)
        root = root->_parent;
    if (char const *why = root->refuses_await(); why && !(_sub_commands.empty() && _queries.empty())) [[unlikely]]
        return status{result_impl{}, error::db_error{error::client_error{why}}, false};
    const bool                     owned        = root->calling_back();
    const bool                     found_result = _result;
    const std::uint64_t            said_before  = root->own_events_();
    std::optional<error::db_error> found_error;
    if (owned)
        found_error = _error;
    else
        _error_kept.reset();

    const bool                     empty_at_entry = _sub_commands.empty() && _queries.empty();
    const bool                     pre_success    = _result && (_error.sqlstate == sqlstate::unknown_code);
    std::optional<error::db_error> pre_failure_error;
    if (empty_at_entry && !pre_success)
        pre_failure_error = _error;

    _error  = error::db_error{no_error_yet};
    _result = true;

    // Drive libev with `listener::current.run(EVRUN_ONCE)` — not `async::run_once()`:
    // fluent `.await()` may run from inside a coroutine body (under `run_ready()`);
    // `async::*` entry points reject that nesting to prevent re-entrant blocking pumps.
    while (!_sub_commands.empty() || !_queries.empty())
        qb::io::async::listener::current.run(EVRUN_ONCE);

    if (empty_at_entry && pre_failure_error.has_value()) {
        _result = false;
        _error  = std::move(*pre_failure_error);
    }

    // Owned -- at entry, or once the pump is over: a session that ended under it (a hook of a live session whose link
    // was lost meanwhile) --, what the connection said during the pump is its word: it stays. Not owned: the neutral
    // baseline, as in 3.3.0 -- kept there, a statement's error passed for a failure of the next empty await() and was
    // handed to a later .error() (QB-1283).
    std::optional<error::db_error> said;
    if (this == root && (owned || root->calling_back()) && root->own_events_() != said_before)
        said = _error;
    status out{std::move(results()), std::move(_error), _result};

    // Neutral baseline for the next fluent chain; `status` owns the moved error/results. Owned: what the connection
    // said meanwhile, else what was found.
    _error  = said ? std::move(*said) : owned ? std::move(*found_error) : error::db_error{no_error_yet};
    _result = owned ? found_result : true;

    return out;
}

} // namespace qb::pg::detail
