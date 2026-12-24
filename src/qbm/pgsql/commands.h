/**
 * @file commands.h
 * @brief PostgreSQL transaction command implementations
 *
 * This file implements the concrete command classes that represent
 * various database operations within transactions. These command classes
 * encapsulate the logic for executing specific types of SQL operations
 * while maintaining transaction state and handling callbacks.
 *
 * The implementation follows a command pattern, where each operation
 * is represented by a specialized command class that inherits from
 * the Transaction base class.
 *
 * @see qb::pg::detail::Transaction
 * @see qb::pg::detail::ISqlQuery
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include "./result_impl.h"
#include "./resultset.h"
#include "./transaction.h"
#include <optional>
#include <type_traits>

namespace qb::pg::detail {
using namespace qb::pg;

/**
 * @brief What a function keeps of a callable it calls after it has returned (Huly QB-1284).
 *
 * A callable given as a temporary or by `std::move` is moved in. One given by name is copied: the caller's object may
 * be gone before the answer -- a lambda named in a function that returns; in an actor, almost every call. `std::ref`
 * shares the caller's object. A const name is kept const. Kept by reference, as through 3.3.0, to be kept alive or
 * moved in: a name whose type cannot be built from it (a function is one), so that what compiled compiles; and one
 * whose class is polymorphic and not final, for a copy could be a slice. Only for a function that kept a reference to
 * every name through 3.3.0: one that copied there keeps `std::decay_t`. The same text in qb and the three modules.
 */
template <typename F>
using kept_callable_t =
    std::conditional_t<std::is_lvalue_reference_v<F>
                           && (!std::is_constructible_v<std::remove_reference_t<F>, F>
                               || (std::is_polymorphic_v<std::remove_cvref_t<F>> && !std::is_final_v<std::remove_cvref_t<F>>) ),
                       F, std::remove_reference_t<F>>;

/**
 * @brief Command for ending a transaction
 *
 * Represents the final phase of a transaction, responsible for
 * committing or rolling back the transaction based on its result status.
 *
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_ERROR>
class End final : public Transaction {
    kept_callable_t<CB_ERROR>    _on_error; ///< Error callback
    std::unique_ptr<Transaction> _kept;     ///< The block that failed in its callback's turn, until this node goes

public:
    void
    hook_keep(std::unique_ptr<Transaction> node, hook_key) noexcept override {
        _kept = std::move(node);
    }
    [[nodiscard]] Transaction *
    hook_kept(hook_key) const noexcept override {
        return _kept.get();
    }
    /// What was queued on the kept block meanwhile -- a coroutine resumed with "not sent" that tries again -- is told
    /// too, never dropped (QB-1283). noexcept by its declaration, as ~Transaction is, and so is the destructor of every
    /// node that keeps a callable: a callable whose own destructor is `noexcept(false)` compiles, by name as through
    /// 3.3.0, which kept a reference to it and destroyed nothing. Should that destructor throw while its node ends, the
    /// program ends (std::terminate), as for any exception that leaves a destructor (Huly QB-1284).
    ~End() noexcept override {
        tell_kept_(_kept.get(), false);
    }

    /**
     * @brief Constructs an End command
     *
     * @param parent Parent transaction
     * @param on_error Callback for error handling
     */
    End(Transaction *parent, CB_ERROR &&on_error)
        : Transaction(parent)
        , _on_error(std::forward<CB_ERROR>(on_error)) {}

    /**
     * @brief Gets the error callback
     *
     * @return The error callback this node keeps
     */
    kept_callable_t<CB_ERROR> &
    get_error_callback() {
        return _on_error;
    }

    /// The block failed: why, so that an await() on the connection reports the block's cause with its ROLLBACK
    /// (Huly QB-1283).
    void
    cause(error::db_error const &why) {
        _error = why;
    }

    /**
     * @brief Initiates the transaction end sequence
     *
     * Creates and queues either a COMMIT or ROLLBACK query
     * based on the transaction's result status.
     */
    void
    on_end_transaction() {
        push_query(_result ? std::unique_ptr<ISqlQuery>(new CommitQuery([]() {}, [this](auto const &err) { _on_error(err); }))
                           : std::unique_ptr<ISqlQuery>(new RollbackQuery(
                                 [this]() { _on_error((error::db_error) error::query_error("rollback processed due to a query failure")); },
                                 [this](auto const &err) { _on_error(err); })));
    }
};

/**
 * @brief Command for beginning a transaction
 *
 * Initiates a new transaction with the specified mode and
 * manages its lifecycle, including setting up the end command.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class Begin final : public Transaction {
    End<CB_ERROR>              *_end;            ///< End command for this transaction
    transaction_mode            _mode;           ///< Transaction mode (isolation level, etc.)
    kept_callable_t<CB_SUCCESS> _on_success;     ///< Success callback
    bool                        _aborted{false}; ///< a failure or a throw of this block's subtree: ROLLBACK, cleared by nothing

    void
    hook_failed(hook_key) noexcept override {
        _aborted = true;
    }

public:
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return _aborted;
    }
    [[nodiscard]] Transaction *
    hook_closer(hook_key) const noexcept override {
        return _end;
    }

    /**
     * @brief Constructs a Begin command
     *
     * @param parent Parent transaction
     * @param end End command for this transaction
     * @param mode Transaction mode
     * @param on_success Callback for successful transaction start
     */
    Begin(Transaction *parent, End<CB_ERROR> *end, transaction_mode mode, CB_SUCCESS &&on_success)
        : Transaction(parent)
        , _end(end)
        , _mode(mode)
        , _on_success(std::forward<CB_SUCCESS>(on_success)) {
        push_query(std::unique_ptr<ISqlQuery>(new BeginQuery(
            mode, parent->get_timeout(),
            [this]() {
                try {
                    _on_success(*this);
                } catch (std::exception const &e) {
                    _result  = false;
                    _aborted = true;
                    _error   = error::client_error{e.what()}; // why, for the block's await() and its fluent .error()
                    if (_parent)
                        _parent->on_sub_command_failed(_error); // and for the connection's await() (QB-1283)
                    _end->get_error_callback()((error::db_error) error::client_error{e.what()});
                }
            },
            [this](auto &&err) { _end->get_error_callback()(err); })));
    }

    /**
     * @brief Finalizes the begin/end pair when this command leaves the queue
     *
     * Replaces destructor-driven commit scheduling for predictable async semantics.
     */
    void
    on_before_pop() override {
        const bool committed = _result && !_aborted; // COMMIT only a block nothing failed (QB-1283)
        _end->result(committed);
        if (!committed)
            _end->cause(_error);
        _end->on_end_transaction();
    }

    /**
     * @brief Handles sub-command status updates
     *
     * Updates this block's result. Why a child failed is recorded in this node's await() frames by the child itself
     * (on_sub_command_failed(): the first failure of the subtree); the root's frames, through the pop (QB-1283).
     *
     * @param status Result status of the sub-command
     */
    void
    on_sub_command_status(bool status) final {
        _result &= status;
        if (!status)
            _aborted = true;
    }

    /// noexcept whatever the destructor of what it keeps says: see ~End().
    ~Begin() noexcept override {}
};

/**
 * @brief Command for ending a savepoint
 *
 * Represents the final phase of a savepoint operation, responsible for
 * releasing or rolling back to the savepoint based on its result status.
 *
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_ERROR>
class EndSavePoint final : public Transaction {
    const std::string              _name;                  ///< Savepoint name
    kept_callable_t<CB_ERROR>      _on_error;              ///< Error callback
    bool                           _force_rollback{false}; ///< Flag to force rollback
    bool                           _error_reported{false}; ///< The savepoint terminal callback fires once
    std::optional<error::db_error> _rollback_cause;        ///< Callback error held until cleanup finishes
    error_snapshot                 _prior_errors;          ///< Ancestor errors from before the savepoint body
    std::unique_ptr<Transaction>   _kept;                  ///< The savepoint that failed in its callback's turn

public:
    void
    hook_keep(std::unique_ptr<Transaction> node, hook_key) noexcept override {
        _kept = std::move(node);
    }
    [[nodiscard]] Transaction *
    hook_kept(hook_key) const noexcept override {
        return _kept.get();
    }
    /// What was queued on the kept savepoint meanwhile is told too, never dropped (QB-1283).
    ~EndSavePoint() noexcept override {
        tell_kept_(_kept.get(), true);
    }

    /**
     * @brief Constructs an EndSavePoint command
     *
     * @param parent Parent transaction
     * @param name Savepoint name
     * @param on_error Callback for error handling
     */
    EndSavePoint(Transaction *parent, std::string &&name, CB_ERROR &&on_error)
        : Transaction(parent)
        , _name(std::move(name))
        , _on_error(std::forward<CB_ERROR>(on_error)) {}

    /**
     * @brief Gets the savepoint name
     *
     * @return std::string const& Reference to the savepoint name
     */
    std::string const &
    get_name() {
        return _name;
    }

    /**
     * @brief Gets the error callback
     *
     * @return The error callback this node keeps
     */
    kept_callable_t<CB_ERROR> &
    get_error_callback() {
        return _on_error;
    }

    /**
     * @brief Force rollback of this savepoint
     *
     * This method can be called to explicitly force rollback
     * of the savepoint regardless of the result status.
     */
    void
    force_rollback() {
        _force_rollback = true;
    }

    void
    report_error(error::db_error const &err) {
        if (!_error_reported) {
            _error_reported = true;
            // A callback that throws is contained, as a block's others are: the enclosing block is aborted (ROLLBACK)
            // with the throw as its cause; the link goes on (QB-1283).
            try {
                _on_error(err);
            } catch (std::exception const &e) {
                aborted_by_(error::client_error{e.what()});
            } catch (...) {
                aborted_by_(error::client_error{"the savepoint's error callback threw a non-standard exception"});
            }
        }
    }

    void
    aborted_by_(error::db_error const &why) {
        _result = false;
        _error  = why;
        if (_parent)
            _parent->on_sub_command_failed(why);
    }

    void
    defer_rollback_error(error::db_error const &err) {
        _rollback_cause = err;
    }

    void
    capture_prior_errors() {
        _prior_errors = parent()->snapshot_error_chain();
    }

    /**
     * @brief Initiates the savepoint end sequence
     *
     * Creates and queues either a RELEASE or ROLLBACK TO savepoint query
     * based on the transaction's result status.
     */
    void
    on_end_savepoint() {
        bool should_release = _result && !_force_rollback;
        push_query(should_release ? std::unique_ptr<ISqlQuery>(new ReleaseSavePointQuery(
                                        _name, []() {},
                                        [this](auto const &err) {
                                            _result = false;
                                            report_error(err);
                                            _parent->on_sub_command_failed(err); // the enclosing block: why
                                        }))
                                  : std::unique_ptr<ISqlQuery>(new RollbackSavePointQuery(
                                        _name,
                                        [this]() {
                                            // ROLLBACK TO leaves the savepoint defined. Release it
                                            // before declaring local recovery to the outer block.
                                            push_query(std::unique_ptr<ISqlQuery>(new ReleaseSavePointQuery(
                                                _name,
                                                [this]() {
                                                    _result = true;
                                                    restore_error_chain(_prior_errors);
                                                    if (_rollback_cause)
                                                        report_error(*_rollback_cause);
                                                    else
                                                        report_error((error::db_error) error::query_error(
                                                            "savepoint rollback processed due to a query failure"));
                                                },
                                                [this](auto const &err) {
                                                    _result = false;
                                                    report_error(err);
                                                    _parent->on_sub_command_failed(err); // the enclosing block: why
                                                })));
                                        },
                                        [this](auto const &err) {
                                            _result = false;
                                            report_error(err);
                                            _parent->on_sub_command_failed(err); // the enclosing block: why
                                        })));
    }
};

/**
 * @brief Command for creating a savepoint
 *
 * Creates a new savepoint within a transaction and manages its lifecycle,
 * including setting up the end savepoint command.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class SavePoint final : public Transaction {
    EndSavePoint<CB_ERROR>     *_end;            ///< End command for this savepoint
    kept_callable_t<CB_SUCCESS> _on_success;     ///< Success callback
    bool                        _created{false}; ///< A failed SAVEPOINT cannot be rolled back to
    bool                        _aborted{false}; ///< its callback threw or its subtree failed: rolled back, its own outcome

    void
    hook_failed(hook_key) noexcept override {
        _aborted = true;
    }
    [[nodiscard]] bool
    hook_recovers(hook_key) const noexcept override {
        return true; // its cleanup rolls back to it: a failure below stops here
    }

public:
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return _aborted;
    }
    [[nodiscard]] Transaction *
    hook_closer(hook_key) const noexcept override {
        return _end;
    }

    /**
     * @brief Constructs a SavePoint command
     *
     * @param parent Parent transaction
     * @param end End command for this savepoint
     * @param on_success Callback for successful savepoint creation
     */
    SavePoint(Transaction *parent, EndSavePoint<CB_ERROR> *end, CB_SUCCESS &&on_success)
        : Transaction(parent)
        , _end(end)
        , _on_success(std::forward<CB_SUCCESS>(on_success)) {
        push_query(std::unique_ptr<ISqlQuery>(new SavePointQuery(
            _end->get_name(),
            [this]() {
                _created = true;
                _end->capture_prior_errors();
                try {
                    _on_success(*this);
                } catch (std::exception const &e) {
                    _result  = false;
                    _aborted = true;
                    _error   = error::client_error{e.what()}; // why, for the savepoint's await() and its fluent .error()
                    _end->force_rollback();                   // Force rollback on exception
                    _end->defer_rollback_error((error::db_error) error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false; // Mark explicitly as failed on error
                _end->report_error(err);
                _parent->on_sub_command_failed(err); // the enclosing block: why (QB-1283)
            })));
    }

    /// Its own outcome comes back before it goes (Huly QB-1283): on_before_pop() handed the enclosing block the cleanup's
    /// result (true), but what was rolled back failed -- an await() of the savepoint reports why, a fluent .error()
    /// chained in it runs and a .then() does not, as for a block.
    ~SavePoint() noexcept override {
        if (_aborted)
            _result = false;
    }

    /**
     * @brief Finalizes the savepoint/end pair when this command leaves the queue
     */
    void
    on_before_pop() override {
        if (!_created)
            return; // SAVEPOINT itself failed: abort the outer transaction
        _end->result(_result);
        _end->on_end_savepoint();
        // The rollback command is now queued ahead of the outer block's remaining
        // commands. Its outcome, not the handled child error, decides the outer block.
        _result = true;
    }

    /**
     * @brief Handles sub-command status updates
     *
     * Updates this savepoint's result; why a child failed is recorded in its frames by the child (on_sub_command_failed()).
     * The parent sees the outcome of the queued rollback/release cleanup instead of the handled child error (QB-1283).
     *
     * @param status Result status of the sub-command
     */
    void
    on_sub_command_status(bool status) final {
        _result &= status;
        if (!status) {
            _aborted = true;
            _end->force_rollback(); // Force rollback on sub-command failure
        }
    }
};

/**
 * @brief Command for executing a simple query
 *
 * Executes a raw SQL expression and handles the callbacks.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class Query final : public Transaction {
    /// Failed -- its callback threw, or a statement it queued failed --, it sends nothing more it queued.
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    kept_callable_t<CB_SUCCESS> _on_success; ///< Success callback
    kept_callable_t<CB_ERROR>   _on_error;   ///< Error callback

public:
    /**
     * @brief Constructs a Query command
     *
     * @param parent Parent transaction
     * @param expr SQL expression to execute
     * @param on_success Callback for successful query execution
     * @param on_error Callback for query execution errors
     */
    Query(Transaction *parent, std::string &&expr, CB_SUCCESS &&on_success, CB_ERROR &&on_error)
        : Transaction(parent)
        , _on_success(std::forward<CB_SUCCESS>(on_success))
        , _on_error(std::forward<CB_ERROR>(on_error)) {
        push_query(std::unique_ptr<ISqlQuery>(new SimpleQuery(
            std::move(expr),
            [this]() {
                try {
                    _on_success(*this);
                } catch (std::exception const &e) {
                    _result = false;
                    note_failure_(error::client_error{e.what()}); // why, on this node too: what it queued is refused with it
                    _on_error((error::db_error) error::client_error{e.what()});
                    if (_parent)
                        _parent->on_sub_command_failed(error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false;
                _on_error(err);
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    /// noexcept whatever the destructor of what it keeps says: see ~End().
    ~Query() noexcept override {}
};

/**
 * @brief Command for executing a query that returns results
 *
 * Executes a SQL query and collects the result set for processing.
 *
 * @tparam CB_SUCCESS Type of success callback that receives the result set
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class ResultQuery final : public Transaction {
    /// Failed -- its callback threw, or a statement it queued failed --, it sends nothing more it queued.
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    kept_callable_t<CB_SUCCESS> _on_success;          ///< Success callback
    kept_callable_t<CB_ERROR>   _on_error;            ///< Error callback
    result_impl                 _results;             ///< Result data storage
    bool                        _mixed_shapes{false}; ///< rows were collected under a RowDescription a later one differs from

    /// Same column count, types and formats: rows of the two statements decode the same way.
    [[nodiscard]] static bool
    same_shape(row_description_type const &a, row_description_type const &b) noexcept {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (a[i].type_oid != b[i].type_oid || a[i].format_code != b[i].format_code)
                return false;
        return true;
    }

public:
    /**
     * @brief Constructs a ResultQuery command
     *
     * @param parent Parent transaction
     * @param expr SQL expression to execute
     * @param on_success Callback for successful query execution with results
     * @param on_error Callback for query execution errors
     */
    ResultQuery(Transaction *parent, std::string &&expr, CB_SUCCESS &&on_success, CB_ERROR &&on_error)
        : Transaction(parent)
        , _on_success(std::forward<CB_SUCCESS>(on_success))
        , _on_error(std::forward<CB_ERROR>(on_error)) {
        push_query(std::unique_ptr<ISqlQuery>(new SimpleQuery(
            std::move(expr),
            [this]() {
                if (_mixed_shapes) { // reported once the server is done with the whole query string
                    _result = false;
                    error::db_error const why =
                        error::client_error{"pgsql: the statements of this simple query returned rows of different shapes into one "
                                            "result -- run them as separate queries"};
                    _on_error(error::db_error{why});
                    if (_parent)
                        _parent->on_sub_command_failed(why);
                    return;
                }
                try {
                    _on_success(*this, resultset(&_results));
                    _parent->results() = std::move(_results);
                } catch (std::exception const &e) {
                    _result = false;
                    note_failure_(error::client_error{e.what()}); // why, on this node too: what it queued is refused with it
                    _on_error((error::db_error) error::client_error{e.what()});
                    if (_parent)
                        _parent->on_sub_command_failed(error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false;
                _on_error(err);
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    /**
     * @brief Handles row description from the query result
     *
     * Stores the row description metadata for the result set. A multi-statement simple query
     * reports one RowDescription per statement that returns rows, and every row lands in this
     * ONE result under the LAST description: statements of the same shape (column count, types,
     * formats) merge, as they always did. A description of a DIFFERENT shape arriving after rows
     * were collected would have those rows decoded against the wrong columns, so the query fails
     * instead, once the server has finished with it; an earlier statement that returned no rows
     * leaves nothing to mis-decode and is simply superseded.
     *
     * @param desc Row description metadata
     */
    void
    on_new_row_description(row_description_type &&desc) final {
        auto &current = _results.row_description();
        if (!_results.rows().empty() && !same_shape(current, desc))
            _mixed_shapes = true;
        current = std::move(desc);
    };

    /**
     * @brief Handles a data row from the query result
     *
     * @param data Row data
     */
    void
    on_new_data_row(row_data &&data) final {
        _results.rows().push_back(std::move(data));
    }

    /**
     * @brief Stores the CommandComplete tag for rows_affected() reporting
     *
     * @param tag CommandComplete tag string
     */
    void
    on_command_complete(const std::string &tag) final {
        _results.set_command_tag(tag);
    }

    /// noexcept whatever the destructor of what it keeps says: see ~End().
    ~ResultQuery() noexcept override {}
};

/**
 * @brief Command for chaining operations
 *
 * Executes a callback after the previous operation if it was successful.
 * This allows for creating chains of dependent operations where each step
 * only executes if the previous operation completed successfully.
 *
 * @tparam CB_SUCCESS Type of success callback
 */
template <typename CB_SUCCESS>
class Then final : public Transaction {
    kept_callable_t<CB_SUCCESS> _on_success; ///< Success callback

public:
    /**
     * @brief Constructs a Then command
     *
     * @param parent Parent transaction
     * @param on_success Callback to execute if the parent's result is successful
     */
    Then(Transaction *parent, CB_SUCCESS &&on_success)
        : Transaction(parent)
        , _on_success(std::forward<CB_SUCCESS>(on_success)) {}

    /**
     * @brief Destructor
     *
     * Executes the success callback if the parent transaction
     * has a successful result status. Any exceptions thrown from the callback
     * will be caught and will cause the parent transaction to be marked as failed.
     */
    ~Then() noexcept {
        if (discarded_() || !parent()->result())
            return;
        try {
            _on_success(*(parent()));
        } catch (std::exception const &e) {
            parent()->fail(error::client_error{e.what()});
        } catch (...) {
            parent()->fail(error::client_error{"then callback threw a non-standard exception"});
        }
    }
};

/**
 * @brief A node that sends nothing: reached once every statement queued before it on its parent has had its
 *        ReadyForQuery (the status of the last one applied), it calls back and leaves.
 * @details Run in its destructor -- reached, or drained by the end of the session --, never when its connection is
 *          being destroyed (Huly QB-1283).
 */
class SyncPoint final : public Transaction {
    std::function<void(Transaction &)> _reached;

public:
    SyncPoint(Transaction *parent, std::function<void(Transaction &)> reached)
        : Transaction(parent)
        , _reached(std::move(reached)) {}

    ~SyncPoint() {
        if (discarded_() || !_reached)
            return;
        try {
            _reached(*parent());
        } catch (...) {
        }
    }
};

inline void give_back_begin(Transaction &tr, block_watch &watch) noexcept; // the count's one giver (below)
/**
 * @brief The BEGIN of a block a unit of work watches: told by the root, at its own `BEGIN` tag, that it OPENED the block
 *        -- the connection then keeps the record --; it fails and succeeds as any statement's node does (Huly QB-1283).
 */
class BlockBegin final : public Transaction {
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    std::shared_ptr<block_watch>             _watch;
    std::function<void(Reply<resultset> &&)> _complete;

public:
    BlockBegin(Transaction *parent, std::string &&sql, std::shared_ptr<block_watch> watch, std::function<void(Reply<resultset> &&)> complete)
        : Transaction(parent)
        , _watch(std::move(watch))
        , _complete(std::move(complete)) {
        _turn_check = true;
        push_query(std::unique_ptr<ISqlQuery>(new SimpleQuery(
            std::move(sql), [this]() { _complete(Reply<resultset>::success(resultset{})); },
            [this](auto const &err) {
                _result      = false;
                _watch->root = _watch->live() ? _watch->root : nullptr; // no block opened: nothing to end from its error on
                _complete(Reply<resultset>::failure(err));
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
        for (Transaction *t = this; t != nullptr; t = t->parent()) // built: the link (block_watch::root), the connection
            _watch->root = t;
        _watch->counted = true; // until given back (give_back_begin()), another unit is refused at its entry
        hook_note_block_begin(+1, hook_key{});
    }

    ~BlockBegin() { // its end -- answered, refused, drained, discarded: the link cut if no block opened, the count given back
        _watch->root = _watch->live() ? _watch->root : nullptr;
        give_back_begin(*this, *_watch);
    }

    /// Not sent at its turn: a block open there (the unit refused, the stream its guest), or its owner gone (QB-1283).
    void
    hook_at_its_turn(bool block_open, hook_key) override {
        if (next_query() == nullptr) // its BEGIN sent and answered: nothing to decide
            return;
        _watch->ends_at_turn = block_ends_now(); // the block it opens, or finds open, lives while this count holds
        if (!block_open && !_watch->abandoned)
            return;
        (void) pop_query();
        _watch->not_opened = true;
        _complete(Reply<resultset>::success(resultset{}));
    }

    void
    hook_on_block_begin(hook_key) noexcept override {
        watch_block_(_watch); // it opened the block, always: sent only on an idle status, and its tag reads that status
    }
};

/**
 * @brief A stream's DECLARE, FETCH, CLOSE, its block's COMMIT or ROLLBACK, or an abandoned block's ROLLBACK: at its turn,
 *        sent only while the block is the one `block` records (hook_at_its_turn()); else a DECLARE or a FETCH completes with
 *        the client's own `34000`, no server fields, the rest is dropped. Sent, it runs as execute()'s (Huly QB-1283).
 */
class StreamStatement final : public Transaction {
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    std::shared_ptr<block_watch>             _block;
    std::function<void(Reply<resultset> &&)> _complete;
    result_impl                              _results;
    bool                                     _abandoned_end; ///< a unit's abandoned block's ROLLBACK (end_abandoned_block_())

public:
    StreamStatement(Transaction *parent, std::string &&sql, std::shared_ptr<block_watch> block,
                    std::function<void(Reply<resultset> &&)> complete, bool abandoned_end = false)
        : Transaction(parent)
        , _block(std::move(block))
        , _complete(std::move(complete))
        , _abandoned_end(abandoned_end) {
        _turn_check = true;
        push_query(std::unique_ptr<ISqlQuery>(new SimpleQuery(
            std::move(sql),
            [this]() {
                _complete(Reply<resultset>::success(resultset(&_results).deep_snapshot()));
                if (_parent)
                    _parent->results() = std::move(_results);
            },
            [this](auto const &err) {
                _result = false;
                _complete(Reply<resultset>::failure(err));
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    void
    hook_at_its_turn(bool /*block_open*/, hook_key) override {
        // A stream's statement -- the streams' abandoned block's ROLLBACK too --: sent while its record's count of block
        // ends (taken at its BEGIN's turn) holds and the record is not ended, abandoned only while it lives: the streams
        // never chain, a chain in their block is another's. A unit's abandoned block's ROLLBACK: sent while its record
        // lives -- at its turn every earlier statement had its ReadyForQuery, so a live record is the block open, the
        // chains it followed since the destruction included. Not sent: 34000, no sentence (not_sent()) (Huly QB-1283).
        const bool holds = block_ends_now() == _block->ends_at_turn && _block->state != block_watch::state_type::ended;
        if (next_query() == nullptr || (_abandoned_end ? _block->live() : holds && (_block->live() || !_block->abandoned)))
            return;
        (void) pop_query();
        _complete(Reply<resultset>::failure(error::db_error{std::string{}, "ERROR", "34000", {}}));
    }

    void
    on_new_row_description(row_description_type &&desc) final {
        _results.row_description() = std::move(desc);
    }

    void
    on_new_data_row(row_data &&data) final {
        _results.rows().push_back(std::move(data));
    }

    void
    on_command_complete(const std::string &tag) final {
        _results.set_command_tag(tag);
    }
};

/**
 * @brief Command for handling errors
 *
 * Executes a callback when an error occurs in the transaction. This provides
 * a mechanism for error handling and recovery within the transaction flow.
 * The error callback is only invoked if the parent transaction has failed.
 *
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_ERROR>
class Error final : public Transaction {
    kept_callable_t<CB_ERROR> _on_error; ///< Error callback

public:
    /**
     * @brief Constructs an Error command
     *
     * @param parent Parent transaction
     * @param on_error Callback to execute if the parent's result is unsuccessful
     */
    Error(Transaction *parent, CB_ERROR &&on_error)
        : Transaction(parent)
        , _on_error(std::forward<CB_ERROR>(on_error)) {}

    /**
     * @brief Destructor
     *
     * Executes the error callback if the parent transaction
     * has an unsuccessful result status. Any exceptions thrown from the callback
     * will be caught and will cause the parent transaction to be marked as failed.
     */
    ~Error() noexcept {
        if (discarded_() || parent()->result())
            return;

        try {
            _on_error(error::db_error{parent()->error()}); // a copy: the callback may end the connection, whose error() it is
        } catch (...) {
            if (parent() && parent()->parent()) {
                parent()->result(false);
            }
        }
    }
};

/**
 * @brief Command for preparing a named query
 *
 * Prepares a SQL statement with the specified name and parameter types.
 * Stores the prepared query in the query storage for future execution.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class Prepare final : public Transaction {
    /// Failed -- its callback threw, or a statement it queued failed --, it sends nothing more it queued.
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    PreparedQuery               _query;      ///< Query to prepare
    kept_callable_t<CB_SUCCESS> _on_success; ///< Success callback
    kept_callable_t<CB_ERROR>   _on_error;   ///< Error callback

public:
    /**
     * @brief Constructs a Prepare command
     *
     * @param parent Parent transaction
     * @param query Prepared query definition
     * @param on_success Callback for successful preparation
     * @param on_error Callback for preparation errors
     */
    Prepare(Transaction *parent, PreparedQuery &&query, CB_SUCCESS &&on_success, CB_ERROR &&on_error)
        : Transaction(parent)
        , _query(std::move(query))
        , _on_success(std::forward<CB_SUCCESS>(on_success))
        , _on_error(std::forward<CB_ERROR>(on_error)) {
        push_query(std::unique_ptr<ISqlQuery>(new ParseQuery(
            _query_storage, _query,
            [this]() {
                try {
                    _on_success(*this, _query_storage.push(std::move(_query)));
                } catch (std::exception const &e) {
                    _result = false;
                    note_failure_(error::client_error{e.what()}); // why, on this node too: what it queued is refused with it
                    _on_error((error::db_error) error::client_error{e.what()});
                    if (_parent)
                        _parent->on_sub_command_failed(error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false;
                _on_error(err);
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    /**
     * @brief Handles row description from query preparation
     *
     * Stores the row description metadata in the prepared query.
     *
     * @param desc Row description metadata
     */
    void
    on_new_row_description(row_description_type &&desc) override {
        _query.row_description = std::move(desc);
    }

    /// noexcept whatever the destructor of what it keeps says: see ~End().
    ~Prepare() noexcept override {}
};

/**
 * @brief Command for executing a prepared query
 *
 * Executes a previously prepared query with the specified parameters.
 * Does not collect result rows.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class ExecutePrepared final : public Transaction {
    /// Failed -- its callback threw, or a statement it queued failed --, it sends nothing more it queued.
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    const std::string           _query_name; ///< Name of the prepared query
    kept_callable_t<CB_SUCCESS> _on_success; ///< Success callback
    kept_callable_t<CB_ERROR>   _on_error;   ///< Error callback

public:
    /**
     * @brief Constructs an ExecutePrepared command
     *
     * @param parent Parent transaction
     * @param query_name Name of the prepared query
     * @param params Parameter values for the query
     * @param on_success Callback for successful execution
     * @param on_error Callback for execution errors
     */
    ExecutePrepared(Transaction *parent, std::string &&query_name, QueryParams &&params, CB_SUCCESS &&on_success, CB_ERROR &&on_error)
        : Transaction(parent)
        , _query_name(std::move(query_name))
        , _on_success(std::forward<CB_SUCCESS>(on_success))
        , _on_error(std::forward<CB_ERROR>(on_error)) {
        push_query(std::unique_ptr<ISqlQuery>(new ExecuteQuery(
            _query_storage, _query_name, std::move(params),
            [this]() {
                try {
                    _on_success(*this);
                } catch (std::exception const &e) {
                    _result = false;
                    note_failure_(error::client_error{e.what()}); // why, on this node too: what it queued is refused with it
                    _on_error((error::db_error) error::client_error{e.what()});
                    if (_parent)
                        _parent->on_sub_command_failed(error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false;
                _on_error(err);
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    /// noexcept whatever the destructor of what it keeps says: see ~End().
    ~ExecutePrepared() noexcept override {}
};

/**
 * @brief Command for executing a prepared query with result retrieval
 *
 * Executes a previously prepared query with the specified parameters
 * and collects the result rows for processing.
 *
 * @tparam CB_SUCCESS Type of success callback that receives the result set
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class QueryPrepared final : public Transaction {
    /// Failed -- its callback threw, or a statement it queued failed --, it sends nothing more it queued.
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    kept_callable_t<CB_SUCCESS> _on_success; ///< Success callback
    kept_callable_t<CB_ERROR>   _on_error;   ///< Error callback
    const std::string           _query_name; ///< Name of the prepared query
    result_impl                 _results;    ///< Result data storage

public:
    /**
     * @brief Constructs a QueryPrepared command
     *
     * @param parent Parent transaction
     * @param query_name Name of the prepared query
     * @param params Parameter values for the query
     * @param on_success Callback for successful execution with results
     * @param on_error Callback for execution errors
     */
    QueryPrepared(Transaction *parent, std::string const &query_name, QueryParams &&params, CB_SUCCESS &&on_success, CB_ERROR &&on_error)
        : Transaction(parent)
        , _on_success(std::forward<CB_SUCCESS>(on_success))
        , _on_error(std::forward<CB_ERROR>(on_error))
        , _query_name(query_name) {
        push_query(std::unique_ptr<ISqlQuery>(new ExecuteQuery(
            _query_storage, _query_name, std::move(params),
            [this]() {
                try {
                    _results.row_description() = _query_storage.get(_query_name).row_description;
                    sync_field_format_codes_with_extended_query_bind(_results.row_description());
                    _on_success(*this, resultset(&_results));
                    _parent->results() = std::move(_results);
                } catch (std::exception const &e) {
                    _result = false;
                    note_failure_(error::client_error{e.what()}); // why, on this node too: what it queued is refused with it
                    _on_error((error::db_error) error::client_error{e.what()});
                    if (_parent)
                        _parent->on_sub_command_failed(error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false;
                _on_error(err);
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    /**
     * @brief Handles a data row from the query result
     *
     * @param data Row data
     */
    void
    on_new_data_row(row_data &&data) final {
        _results.rows().push_back(std::move(data));
    }

    /**
     * @brief Stores the CommandComplete tag for rows_affected() reporting
     *
     * @param tag CommandComplete tag string
     */
    void
    on_command_complete(const std::string &tag) final {
        _results.set_command_tag(tag);
    }

    /// noexcept whatever the destructor of what it keeps says: see ~End().
    ~QueryPrepared() noexcept override {}
};

} // namespace qb::pg::detail

// ---------------------------------------------------------------------------
// Template + inline definitions for qb::pg::detail::Transaction, merged here
// from the retired transaction.inl and transaction_coro.inl (3.0).
//
// They live at the tail of commands.h rather than transaction.h because
// commands.h is the header that CLOSES the cycle: transaction.h (included at
// :26 above) only declares Transaction, while the bodies below need the
// complete command types defined above. This is byte-for-byte the position the
// `#include "./transaction.inl"` that used to occupy this line spliced them
// into, so the preprocessed token stream of commands.h is unchanged.
//
// The include block below is the UNION of the two retired files' blocks.
// transaction_coro.inl's seven includes used to be spliced INSIDE
// `namespace qb::pg::detail` and were no-ops only because transaction.inl's own
// block had already pulled the same headers in first. That is a live trap, not
// a style point: deleting <fstream> from this block was measured to reparse
// <fstream> inside the namespace and emit 20 errors led by
// "no template named 'basic_streambuf'; did you mean '::std::basic_streambuf'?".
// Hoisting them here makes that unreachable.
//
// Not carried over: each merged file's own `#pragma once` and transaction.inl's
// self-include of commands.h. Both were no-ops at this point.
// A template's body sits at the tail of the header that declares it: 3.0 retired the .inl files.
// ---------------------------------------------------------------------------

#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "./pg_awaiter.h"
#include "./pg_notify_sql.h"
#include "./transaction.h"

namespace qb::pg::detail {

// --- The callback forms: begin, savepoint, execute, prepare, then, success, error, the file forms, notify, listen,
// unlisten, unlisten_all. Each calls its callables after it has returned, so each owns them (kept_callable_t, Huly
// QB-1284): a callable given as a temporary or by `std::move` is moved in; one given by name is copied -- the caller's
// object may be gone before the answer --, with the type the name has, const included: a const name is called as a
// const object. The copy is made by the call, which throws what the copy throws and queues nothing. `std::ref` shares
// the caller's object instead: it must then live until the last call. A named callable is kept by reference when its
// type cannot be built from the name -- no usable copy; a function --, or is a polymorphic class that is not final (a
// copy could slice it): keep it alive until its last call, or move it in. One callable is outside these two cases, as
// 3.3.0 already copied it whatever its type: the success callable of listen, unlisten and unlisten_all, copied as the
// type named -- a reference there would take a program that worked into freed memory --, and refused at compile time
// when it cannot be copied: move it in. A callable is destroyed with its statement -- answered, refused, or dropped
// with the connection --, whose destructor is noexcept: a copy whose own destructor throws there ends the program.

/**
 * @brief Begins a new transaction with success and error callbacks
 *
 * Initiates a new PostgreSQL transaction with the specified mode and callbacks.
 * If the database is already in a transaction, the error callback is invoked.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param on_success Callback invoked when transaction begins successfully
 * @param on_error Callback invoked if transaction fails to begin
 * @param mode Transaction isolation mode
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::begin(CB_SUCCESS &&on_success, CB_ERROR &&on_error, transaction_mode mode) {
    if (_parent) {
        on_error((error::db_error) error::query_error("already in transaction"));
    } else {
        // The closing node is owned while the opening one is built -- its callable's copy may throw --, then handed to
        // the queue as before: the opening node points at it from its first push on.
        std::unique_ptr<End<CB_ERROR>> end{new End<CB_ERROR>(this, std::forward<CB_ERROR>(on_error))};
        std::unique_ptr<Transaction>   begin{new Begin<CB_SUCCESS, CB_ERROR>(this, end.get(), mode, std::forward<CB_SUCCESS>(on_success))};
        Transaction *const             closing = end.release();
        push_transaction(std::move(begin));
        push_transaction(std::unique_ptr<Transaction>(closing));
    }
    return *this;
}

/**
 * @brief Begins a new transaction with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @param on_success Callback invoked when transaction begins successfully
 * @param mode Transaction isolation mode
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::begin(CB_SUCCESS &&on_success, transaction_mode mode) {
    return begin(std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {}, mode);
}

/**
 * @brief Creates a savepoint within a transaction
 *
 * Creates a named savepoint within the current transaction, allowing for
 * partial rollback if needed.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param name Name of the savepoint to create
 * @param on_success Callback invoked when savepoint is created successfully
 * @param on_error Callback invoked if savepoint creation fails
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::savepoint(std::string_view name, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    // As begin(): the closing node is owned while the opening one is built.
    std::unique_ptr<EndSavePoint<CB_ERROR>> end{new EndSavePoint<CB_ERROR>(this, std::string(name), std::forward<CB_ERROR>(on_error))};
    std::unique_ptr<Transaction> savepoint{new SavePoint<CB_SUCCESS, CB_ERROR>(this, end.get(), std::forward<CB_SUCCESS>(on_success))};
    Transaction *const           closing = end.release();
    push_transaction(std::move(savepoint));
    push_transaction(std::unique_ptr<Transaction>(closing));
    return *this;
}

/**
 * @brief Creates a savepoint with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @param name Name of the savepoint to create
 * @param on_success Callback invoked when savepoint is created successfully
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::savepoint(std::string_view name, CB_SUCCESS &&on_success) {
    return savepoint(name, std::forward<CB_SUCCESS>(on_success), [](error::db_error) {});
}

/**
 * @brief Executes a SQL query with success and error callbacks
 *
 * Executes the specified SQL expression and invokes appropriate callbacks
 * based on the result. Automatically detects callback signature to determine
 * if result data should be returned.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param expr SQL expression to execute
 * @param on_success Callback invoked when query succeeds
 * @param on_error Callback invoked if query fails
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::execute(std::string_view expr, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    if constexpr (std::is_invocable_v<CB_SUCCESS, Transaction &, resultset>) {
        push_transaction(std::unique_ptr<Transaction>(new ResultQuery<CB_SUCCESS, CB_ERROR>(
            this, std::string(expr), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error))));
    } else if constexpr (std::is_invocable_v<CB_SUCCESS, Transaction &>) {
        push_transaction(std::unique_ptr<Transaction>(
            new Query<CB_SUCCESS, CB_ERROR>(this, std::string(expr), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error))));
    } else {
        static_assert(std::is_invocable_v<CB_SUCCESS, Transaction &, resultset> || std::is_invocable_v<CB_SUCCESS, Transaction &>,
                      "execute callback must accept (Transaction&) or (Transaction&, resultset)");
    }

    return *this;
}

/**
 * @brief Executes a SQL query with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param expr SQL expression to execute
 * @param on_success Callback invoked when query succeeds
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::execute(std::string_view expr, CB_SUCCESS &&on_success) {
    return execute(std::string(expr), std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {});
}

/**
 * @brief Prepares a statement with success and error callbacks
 *
 * Creates a prepared statement that can be reused with different parameters.
 * Parameter types must be specified at preparation time.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name to assign to the prepared statement
 * @param expr SQL expression with parameter placeholders
 * @param types Sequence of PostgreSQL OIDs for parameter types
 * @param on_success Callback invoked when preparation succeeds
 * @param on_error Callback invoked if preparation fails
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::prepare(std::string_view query_name, std::string_view expr, type_oid_sequence &&types, CB_SUCCESS &&on_success,
                     CB_ERROR &&on_error) {
    PreparedQuery query{std::string(query_name), std::string(expr), std::move(types), {}};

    push_transaction(std::unique_ptr<Transaction>(
        new Prepare<CB_SUCCESS, CB_ERROR>(this, std::move(query), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error))));
    return *this;
}

/**
 * @brief Prepares a statement with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name to assign to the prepared statement
 * @param expr SQL expression with parameter placeholders
 * @param types Sequence of PostgreSQL OIDs for parameter types
 * @param on_success Callback invoked when preparation succeeds
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::prepare(std::string_view query_name, std::string_view expr, type_oid_sequence &&types, CB_SUCCESS &&on_success) {
    return prepare(query_name, expr, std::move(types), std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {});
}

/**
 * @brief Executes a prepared statement with parameters and callbacks
 *
 * Executes a previously prepared statement with the given parameters.
 * Automatically detects callback signature to determine if result data
 * should be returned.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name of the prepared statement to execute
 * @param params Parameters to bind to the prepared statement
 * @param on_success Callback invoked when execution succeeds
 * @param on_error Callback invoked if execution fails
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::execute(std::string_view query_name, QueryParams &&params, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    if constexpr (std::is_invocable_v<CB_SUCCESS, Transaction &, resultset>) {
        push_transaction(std::unique_ptr<Transaction>(new QueryPrepared<CB_SUCCESS, CB_ERROR>(
            this, std::string(query_name), std::move(params), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error))));
    } else if constexpr (std::is_invocable_v<CB_SUCCESS, Transaction &>) {
        push_transaction(std::unique_ptr<Transaction>(new ExecutePrepared<CB_SUCCESS, CB_ERROR>(
            this, std::string(query_name), std::move(params), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error))));
    } else {
        static_assert(std::is_invocable_v<CB_SUCCESS, Transaction &, resultset> || std::is_invocable_v<CB_SUCCESS, Transaction &>,
                      "execute callback must accept (Transaction&) or (Transaction&, resultset)");
    }
    return *this;
}

/**
 * @brief Executes a prepared statement with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name of the prepared statement to execute
 * @param params Parameters to bind to the prepared statement
 * @param on_success Callback invoked when execution succeeds
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::execute(std::string_view query_name, QueryParams &&params, CB_SUCCESS &&on_success) {
    return execute(query_name, std::move(params), std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {});
}

/**
 * @brief Executes a prepared statement with parameters in different order
 *
 * Alternative overload with reordered parameters for convenience.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name of the prepared statement to execute
 * @param on_success Callback invoked when execution succeeds
 * @param params Parameters to bind to the prepared statement
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::execute(std::string_view query_name, CB_SUCCESS &&on_success, QueryParams &&params) {
    return execute(query_name, std::move(params), std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {});
}

/**
 * @brief Registers a callback to be executed upon successful operation
 *
 * Adds a callback to be executed after the previous operation completes
 * successfully. Used for chaining operations in a fluent API style.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @param on_success Callback to execute on success
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::then(CB_SUCCESS &&on_success) {
    push_transaction(std::unique_ptr<Transaction>(new Then<CB_SUCCESS>(this, std::forward<CB_SUCCESS>(on_success))));
    return *this;
}

/**
 * @brief Alias for then() - registers a success callback
 *
 * Alternative name for the then() method with identical functionality.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @param on_success Callback to execute on success
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::success(CB_SUCCESS &&on_success) {
    push_transaction(std::unique_ptr<Transaction>(new Then<CB_SUCCESS>(this, std::forward<CB_SUCCESS>(on_success))));
    return *this;
}

/**
 * @brief Registers a callback to be executed upon operation failure
 *
 * Adds a callback to be executed if the previous operation fails.
 * Used for error handling in a fluent API style.
 *
 * @tparam CB_ERROR Type of error callback function
 * @param on_error Callback to execute on error
 * @return Reference to this transaction for method chaining
 */
template <typename CB_ERROR>
Transaction &
Transaction::error(CB_ERROR &&on_error) {
    push_transaction(std::unique_ptr<Transaction>(new Error<CB_ERROR>(this, std::forward<CB_ERROR>(on_error))));
    return *this;
}

/**
 * @brief Prepares a SQL query from a file with success and error callbacks
 *
 * This method reads the SQL query from a file and prepares it with the specified
 * parameter types. If the file cannot be read, the error callback is invoked
 * and an exception is thrown. Only the file's own failure is reported so: what
 * the statement throws as it takes its callables -- a copy that throws --
 * propagates as it is, and the error callback is not called for it.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name to assign to the prepared statement
 * @param file_path Path to the file containing the SQL query
 * @param types Sequence of PostgreSQL OIDs for parameter types
 * @param on_success Callback invoked when preparation succeeds
 * @param on_error Callback invoked if preparation fails (called before exception is thrown)
 * @return Reference to this transaction for method chaining
 * @throws error::query_error If file doesn't exist, can't be opened, or there's an error reading it
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::prepare_file(std::string_view query_name, const std::filesystem::path &file_path, type_oid_sequence &&types,
                          CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    std::string sql_query; // read inside the try, used after it
    try {
        // Check if file exists
        if (!std::filesystem::exists(file_path))
            throw error::query_error("SQL file not found: " + file_path.string());

        // Open and read the file
        std::ifstream file(file_path, std::ios::binary); // every octet: in text mode, Windows drops a CR and ends at a 0x1A
        if (!file.is_open())
            throw error::query_error("Cannot open SQL file: " + file_path.string());

        // Read the entire file content into a string
        std::stringstream buffer;
        buffer << file.rdbuf();
        sql_query = buffer.str();
    } catch (const std::exception &e) {
        auto err = error::query_error("Error reading SQL file: " + std::string(e.what()));
        on_error(err);
        throw err;
    }
    // Call the regular prepare method with the file content, out of the try: what it throws as it takes its callables
    // -- a copy that throws -- is not the file's, propagates as it is, and is told to no callback (Huly QB-1284).
    return prepare(query_name, sql_query, std::move(types), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error));
}

/**
 * @brief Prepares a SQL query from a file with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param query_name Name to assign to the prepared statement
 * @param file_path Path to the file containing the SQL query
 * @param types Sequence of PostgreSQL OIDs for parameter types
 * @param on_success Callback invoked when preparation succeeds
 * @return Reference to this transaction for method chaining
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::prepare_file(std::string_view query_name, const std::filesystem::path &file_path, type_oid_sequence &&types,
                          CB_SUCCESS &&on_success) {
    return prepare_file(query_name, file_path, std::move(types), std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {});
}

/**
 * @brief Executes a SQL query from a file with success and error callbacks
 *
 * This method reads the SQL query from a file and executes it.
 * If the file cannot be read, the error callback is invoked
 * and an exception is thrown. Only the file's own failure is reported so: what
 * the statement throws as it takes its callables -- a copy that throws --
 * propagates as it is, and the error callback is not called for it.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam CB_ERROR Type of error callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param file_path Path to the file containing the SQL query
 * @param on_success Callback invoked when execution succeeds
 * @param on_error Callback invoked if execution fails (called before exception is thrown)
 * @return Reference to this transaction for method chaining
 * @throws error::query_error If file doesn't exist, can't be opened, or there's an error reading it
 */
template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::execute_file(const std::filesystem::path &file_path, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    std::string sql_query; // read inside the try, used after it
    try {
        // Check if file exists
        if (!std::filesystem::exists(file_path))
            throw error::query_error("SQL file not found: " + file_path.string());

        // Open and read the file
        std::ifstream file(file_path, std::ios::binary); // every octet: in text mode, Windows drops a CR and ends at a 0x1A
        if (!file.is_open())
            throw error::query_error("Cannot open SQL file: " + file_path.string());

        // Read the entire file content into a string
        std::stringstream buffer;
        buffer << file.rdbuf();
        sql_query = buffer.str();
    } catch (const std::exception &e) {
        auto err = error::query_error("Error reading SQL file: " + std::string(e.what()));
        on_error(err);
        throw err;
    }
    // Call the regular execute method with the file content, out of the try: what it throws as it takes its callables
    // -- a copy that throws -- is not the file's, propagates as it is, and is told to no callback (Huly QB-1284).
    return execute(sql_query, std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error));
}

/**
 * @brief Executes a SQL query from a file with only success callback
 *
 * Simplified version that uses an empty error callback.
 *
 * @tparam CB_SUCCESS Type of success callback function
 * @tparam Dummy SFINAE enabler (not used in implementation)
 * @param file_path Path to the file containing the SQL query
 * @param on_success Callback invoked when execution succeeds
 * @return Reference to this transaction for method chaining
 * @throws error::query_error If file doesn't exist, can't be opened, or there's an error reading it
 */
template <typename CB_SUCCESS>
Transaction &
Transaction::execute_file(const std::filesystem::path &file_path, CB_SUCCESS &&on_success) {
    return execute_file(file_path, std::forward<CB_SUCCESS>(on_success), [](error::db_error const &) {});
}

namespace detail_subscription {

/**
 * @brief The SQL of a NOTIFY, a LISTEN or an UNLISTEN, as `build` gives it: a channel it refuses is told to
 *        `on_error` and thrown again.
 * @details Apart from the queuing of the statement, on purpose: what execute() throws as it takes its callables -- a
 *          copy that throws -- is no refused channel, is told to no callback and propagates as it is (Huly QB-1284).
 *          The string is built in its caller's place, as through 3.3.0: this costs a call no move of it.
 */
template <typename Build, typename CB_ERROR>
[[nodiscard]] std::string
sql_or_tell(Build &&build, CB_ERROR &on_error) {
    try {
        return build();
    } catch (error::db_error const &e) {
        on_error(e);
        throw;
    }
}

} // namespace detail_subscription

template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::notify(std::string_view channel, std::string_view payload, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    const std::string sql = detail_subscription::sql_or_tell([&] { return build_notify_sql(channel, payload); }, on_error);
    return execute(std::string_view(sql), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error));
}

template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::notify(std::string_view channel, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    const std::string sql = detail_subscription::sql_or_tell([&] { return build_notify_sql(channel, {}); }, on_error);
    return execute(std::string_view(sql), std::forward<CB_SUCCESS>(on_success), std::forward<CB_ERROR>(on_error));
}

namespace detail_subscription {

/**
 * @brief The success callback of an API LISTEN / UNLISTEN: records the change on the connection (Huly
 *        QB-111), then calls the user's callback in whichever of its two shapes it has.
 */
template <typename CB_SUCCESS>
[[nodiscard]] auto
recording(Transaction::subscription_change change, std::string_view channel, CB_SUCCESS &&on_success) {
    return [change, ch = std::string(channel), cb = std::forward<CB_SUCCESS>(on_success)](Transaction &t, resultset rs) mutable {
        t.on_subscription_changed(change, ch);
        if constexpr (std::is_invocable_v<std::decay_t<CB_SUCCESS> &, Transaction &, resultset>)
            cb(t, std::move(rs));
        else
            cb(t);
    };
}

} // namespace detail_subscription

template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::listen(std::string_view channel, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    const std::string sql = detail_subscription::sql_or_tell([&] { return build_listen_sql(channel); }, on_error);
    return execute(std::string_view(sql),
                   detail_subscription::recording(subscription_change::listen, channel, std::forward<CB_SUCCESS>(on_success)),
                   std::forward<CB_ERROR>(on_error));
}

template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::unlisten(std::string_view channel, CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    const std::string sql = detail_subscription::sql_or_tell([&] { return build_unlisten_sql(channel); }, on_error);
    return execute(std::string_view(sql),
                   detail_subscription::recording(subscription_change::unlisten, channel, std::forward<CB_SUCCESS>(on_success)),
                   std::forward<CB_ERROR>(on_error));
}

template <typename CB_SUCCESS, typename CB_ERROR>
Transaction &
Transaction::unlisten_all(CB_SUCCESS &&on_success, CB_ERROR &&on_error) {
    return execute(std::string_view(build_unlisten_all_sql()),
                   detail_subscription::recording(subscription_change::unlisten_all, {}, std::forward<CB_SUCCESS>(on_success)),
                   std::forward<CB_ERROR>(on_error));
}

// --- No-callback overloads: same names as the callback API, return awaiters ---
// Merged from the retired transaction_coro.inl. These sit INSIDE
// namespace qb::pg::detail on purpose -- the anonymous namespace below is
// qb::pg::detail::{anonymous}, and the Transaction:: bodies are unqualified.
// The include block that used to head this file has been hoisted out of the
// namespace, into the block at the top of this merge site.

namespace {

/** Append `; SET LOCAL statement_timeout = N` (ms) when @p timeout_ms &gt; 0. */
inline void
pg_append_set_local_statement_timeout(std::string &sql, qb::duration timeout) {
    const auto timeout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
    if (timeout_ms <= 0)
        return;
    sql += "; SET LOCAL statement_timeout = ";
    sql += std::to_string(timeout_ms);
}

[[nodiscard]] inline bool
pg_savepoint_name_ok(std::string_view name) noexcept {
    if (name.empty() || name.size() > 63)
        return false;
    for (unsigned char const c : name) {
        if (std::isalnum(c) != 0 || c == '_')
            continue;
        return false;
    }
    return true;
}

[[nodiscard]] inline pg_reply_awaiter<resultset>
pg_fail_resultset(error::db_error err) {
    return pg_reply_awaiter<resultset>{[e = std::move(err)](pg_coro_complete<resultset> complete) mutable {
        complete(::qb::pg::Reply<resultset>::failure(std::move(e)));
    }};
}

[[nodiscard]] inline pg_reply_awaiter<void>
pg_fail_void(error::db_error err) {
    return pg_reply_awaiter<void>{[e = std::move(err)](pg_coro_complete<void> complete) mutable {
        complete(::qb::pg::Reply<void>::failure(std::move(e)));
    }};
}

/** Awaiter that resolves immediately with a failure (any Reply<T>). */
template <typename T>
[[nodiscard]] inline pg_reply_awaiter<T>
pg_fail(error::db_error err) {
    return pg_reply_awaiter<T>{[e = std::move(err)](pg_coro_complete<T> complete) mutable {
        complete(::qb::pg::Reply<T>::failure(std::move(e)));
    }};
}

/** Connection-down error used to fail a query/execute/prepare submitted on a closed handle. */
[[nodiscard]] inline error::connection_error
pg_not_connected_error() {
    return error::connection_error("connection is not established; query rejected (the handle is disconnected)");
}

/** Simple query that returns no meaningful rowset: completion → Reply<void>. */
[[nodiscard]] inline pg_reply_awaiter<void>
pg_execute_void_sql(Transaction *self, std::string sql) {
    return pg_reply_awaiter<void>{[self, sql = std::move(sql)](pg_coro_complete<void> complete) mutable {
        self->execute(
            std::string_view(sql), [complete](Transaction &, resultset) mutable { complete(::qb::pg::Reply<void>::success()); },
            [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<void>::failure(e)); });
    }};
}

template <typename Build>
[[nodiscard]] inline pg_reply_awaiter<void>
pg_try_build_and_execute_void_sql(Transaction *self, Build &&build) {
    std::string sql;
    try {
        sql = std::forward<Build>(build)();
    } catch (error::db_error const &e) {
        return pg_fail_void(e);
    }
    return pg_execute_void_sql(self, std::move(sql));
}

/** A LISTEN / UNLISTEN through the coroutine API: records the change on success (Huly QB-111). */
template <typename Build>
[[nodiscard]] inline pg_reply_awaiter<void>
pg_subscription_sql(Transaction *self, Transaction::subscription_change change, std::string_view channel, Build &&build) {
    std::string sql;
    try {
        sql = std::forward<Build>(build)();
    } catch (error::db_error const &e) {
        return pg_fail_void(e);
    }
    return pg_reply_awaiter<void>{[self, change, ch = std::string(channel), sql = std::move(sql)](pg_coro_complete<void> complete) mutable {
        self->execute(
            std::string_view(sql),
            [complete, change, ch](Transaction &t, resultset) mutable {
                t.on_subscription_changed(change, ch);
                complete(::qb::pg::Reply<void>::success());
            },
            [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<void>::failure(e)); });
    }};
}

} // namespace

inline pg_reply_awaiter<resultset>
Transaction::execute(std::string_view expr) {
    if (!is_connection_usable())
        return pg_fail<resultset>(pg_not_connected_error());
    return pg_reply_awaiter<resultset>{[this, sql = std::string(expr)](pg_coro_complete<resultset> complete) {
        this->execute(
            std::string_view(sql),
            [complete](Transaction &, resultset rs) mutable { complete(::qb::pg::Reply<resultset>::success(rs.deep_snapshot())); },
            [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<resultset>::failure(e)); });
    }};
}

inline pg_reply_awaiter<PreparedQuery>
Transaction::prepare(std::string_view query_name, std::string_view expr, type_oid_sequence types) {
    if (!is_connection_usable())
        return pg_fail<PreparedQuery>(pg_not_connected_error());
    return pg_reply_awaiter<PreparedQuery>{[this, qn = std::string(query_name), ex = std::string(expr),
                                            t = std::move(types)](pg_coro_complete<PreparedQuery> complete) mutable {
        this->prepare(
            std::string_view(qn), std::string_view(ex), std::move(t),
            [complete](Transaction &, PreparedQuery const &pq) mutable {
                complete(::qb::pg::Reply<PreparedQuery>::success(PreparedQuery{pq}));
            },
            [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<PreparedQuery>::failure(e)); });
    }};
}

inline pg_reply_awaiter<resultset>
Transaction::execute(std::string_view query_name, QueryParams &&params) {
    if (!is_connection_usable())
        return pg_fail<resultset>(pg_not_connected_error());
    return pg_reply_awaiter<resultset>{[this, qn = std::string(query_name),
                                        p = std::move(params)](pg_coro_complete<resultset> complete) mutable {
        this->execute(
            std::string_view(qn), std::move(p),
            [complete](Transaction &, resultset rs) mutable { complete(::qb::pg::Reply<resultset>::success(rs.deep_snapshot())); },
            [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<resultset>::failure(e)); });
    }};
}

/** One queued command owns both phases of an inline unnamed query. */
template <typename CB_SUCCESS, typename CB_ERROR>
class InlineQuery final : public Transaction {
    /// Failed -- its callback threw, or a statement it queued failed --, it sends nothing more it queued.
    [[nodiscard]] bool
    hook_failed_block(hook_key) const noexcept override {
        return !_result;
    }

    PreparedQuery _query;
    QueryParams   _params;
    CB_SUCCESS    _on_success;
    CB_ERROR      _on_error;
    result_impl   _results;

public:
    InlineQuery(Transaction *parent, std::string sql, QueryParams params, CB_SUCCESS &&on_success, CB_ERROR &&on_error)
        : Transaction(parent)
        , _query{"", std::move(sql), {}, {}}
        , _params(std::move(params))
        , _on_success(std::forward<CB_SUCCESS>(on_success))
        , _on_error(std::forward<CB_ERROR>(on_error)) {
        _query.param_types.reserve(_params.param_types().size());
        for (integer type : _params.param_types())
            _query.param_types.push_back(static_cast<oid>(type));

        push_query(std::unique_ptr<ISqlQuery>(new ParseQuery(
            _query_storage, _query,
            [this]() {
                try {
                    if (!_result)
                        throw error::client_error("invalid row description for inline query");
                    _query_storage.push(std::move(_query));
                    // Still inside this command at ReadyForQuery: the driver sends Bind
                    // before it can admit the next command's Parse.
                    push_query(std::unique_ptr<ISqlQuery>(new ExecuteQuery(
                        _query_storage, "", std::move(_params),
                        [this]() {
                            try {
                                _results.row_description() = _query_storage.get("").row_description;
                                sync_field_format_codes_with_extended_query_bind(_results.row_description());
                                _on_success(*this, resultset(&_results));
                                _parent->results() = std::move(_results);
                            } catch (std::exception const &e) {
                                _result = false;
                                note_failure_(
                                    error::client_error{e.what()}); // why, on this node too: what it queued is refused with that error
                                _on_error((error::db_error) error::client_error{e.what()});
                                if (_parent)
                                    _parent->on_sub_command_failed(error::client_error{e.what()});
                            }
                        },
                        [this](auto const &err) {
                            _result = false;
                            _on_error(err);
                            if (_parent)
                                _parent->on_sub_command_failed(err);
                        })));
                } catch (std::exception const &e) {
                    _result = false;
                    note_failure_(error::client_error{e.what()}); // why, on this node too: what it queued is refused with it
                    _on_error((error::db_error) error::client_error{e.what()});
                    if (_parent)
                        _parent->on_sub_command_failed(error::client_error{e.what()});
                }
            },
            [this](auto const &err) {
                _result = false;
                _on_error(err);
                if (_parent)
                    _parent->on_sub_command_failed(err);
            })));
    }

    void
    on_new_row_description(row_description_type &&desc) final {
        _query.row_description = std::move(desc);
    }

    void
    on_new_data_row(row_data &&data) final {
        _results.rows().push_back(std::move(data));
    }

    void
    on_command_complete(const std::string &tag) final {
        _results.set_command_tag(tag);
    }
};

inline pg_reply_awaiter<resultset>
Transaction::query_inline(std::string sql, QueryParams params) {
    if (!is_connection_usable())
        return pg_fail<resultset>(pg_not_connected_error());
    return pg_reply_awaiter<resultset>{[this, sql = std::move(sql), params = std::move(params)](pg_coro_complete<resultset> complete) mutable {
        push_transaction(std::unique_ptr<Transaction>(new InlineQuery(
            this, std::move(sql), std::move(params),
            [complete](Transaction &, resultset rs) mutable { complete(::qb::pg::Reply<resultset>::success(rs.deep_snapshot())); },
            [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<resultset>::failure(e)); })));
    }};
}

inline pg_reply_awaiter<resultset>
Transaction::begin(transaction_mode mode) {
    std::string sql = "BEGIN ";
    sql += to_string(mode);
    pg_append_set_local_statement_timeout(sql, get_timeout());
    return execute(std::string_view(sql));
}

inline pg_reply_awaiter<resultset>
Transaction::begin() {
    return begin(transaction_mode{});
}

inline pg_reply_awaiter<resultset>
Transaction::commit() {
    return execute("COMMIT");
}

inline pg_reply_awaiter<resultset>
Transaction::rollback() {
    return execute("ROLLBACK");
}

/// Resumes once every statement queued on `tr` before it has had its ReadyForQuery, the status of the last one applied:
/// the server's word on the block a unit watches is then in its record (block_watch) (Huly QB-1283).
inline pg_reply_awaiter<void>
sync_point(Transaction &tr) {
    return pg_reply_awaiter<void>{[&tr](pg_coro_complete<void> complete) {
        tr.push_transaction(std::unique_ptr<Transaction>(
            new SyncPoint(&tr, [complete = std::move(complete)](Transaction &) mutable { complete(::qb::pg::Reply<void>::success()); })));
    }};
}

/// The unit's BEGIN -- or a stream's --, which arms `watch` if it opens the block (BlockBegin).
inline pg_reply_awaiter<resultset>
begin_watched(Transaction &tr, transaction_mode mode, std::shared_ptr<block_watch> watch) {
    if (!tr.is_connection_usable())
        return pg_fail<resultset>(pg_not_connected_error());
    std::string sql = "BEGIN ";
    sql += to_string(mode);
    pg_append_set_local_statement_timeout(sql, tr.get_timeout());
    return pg_reply_awaiter<resultset>{[&tr, sql = std::move(sql), watch = std::move(watch)](pg_coro_complete<resultset> complete) mutable {
        tr.push_transaction(std::unique_ptr<Transaction>(new BlockBegin(&tr, std::move(sql), std::move(watch), std::move(complete))));
    }};
}

/// A stream's DECLARE, FETCH or CLOSE, sent at its turn only while `block` -- the block its cursor lives in -- has not
/// ended (StreamStatement) (Huly QB-1283).
inline pg_reply_awaiter<resultset>
stream_statement(Transaction &tr, std::string sql, std::shared_ptr<block_watch> block) {
    if (!tr.is_connection_usable())
        return pg_fail<resultset>(pg_not_connected_error());
    return pg_reply_awaiter<resultset>{[&tr, sql = std::move(sql), block = std::move(block)](pg_coro_complete<resultset> complete) mutable {
        tr.push_transaction(std::unique_ptr<Transaction>(new StreamStatement(&tr, std::move(sql), std::move(block), std::move(complete))));
    }};
}

/// The owner of a watched block: a frame destroyed while its block may be open (a deadline, a when_any lost) leaves that
/// block to the rule of an abandoned block (end_abandoned_block_()), reached through the record's link only
/// (block_watch::root): set while the connection holds the BEGIN's node or the record armed, cut by that node's end
/// without a block, by the block's end, the session's end and the connection's destruction -- so a frame that finishes,
/// or outlives its connection or its node, calls nothing. `alive`: the connection's liveness, held by value (QB-1283).
struct block_owner {
    std::shared_ptr<block_watch> watch;
    liveness                     alive;

    ~block_owner() {
        if (watch->root != nullptr)
            (void) watch->root->end_abandoned_block_(watch);
    }
};

inline pg_reply_awaiter<resultset>
Transaction::savepoint(std::string_view name) {
    if (!pg_savepoint_name_ok(name))
        return pg_fail_resultset(error::client_error{"invalid savepoint name (use non-empty alphanumeric/underscore, max 63)"});
    // Quote the identifier exactly like the callback SavePointQuery path (queries.h) so a name means
    // the SAME savepoint through either API: unquoted, PostgreSQL case-folds "MyPoint" to mypoint and
    // rejects a digit-leading name outright, while the quoted callback path preserves it — mixing the
    // APIs on one name would then silently miss. Quoting also keeps injection impossible on its own
    // (the validator above is belt-and-suspenders).
    std::string sql = "SAVEPOINT " + pg_quote_identifier(std::string(name));
    return execute(std::string_view(sql));
}

inline pg_reply_awaiter<resultset>
Transaction::rollback_savepoint(std::string_view name) {
    if (!pg_savepoint_name_ok(name))
        return pg_fail_resultset(error::client_error{"invalid savepoint name (use non-empty alphanumeric/underscore, max 63)"});
    std::string sql = "ROLLBACK TO SAVEPOINT " + pg_quote_identifier(std::string(name));
    return execute(std::string_view(sql));
}

inline pg_reply_awaiter<resultset>
Transaction::release_savepoint(std::string_view name) {
    if (!pg_savepoint_name_ok(name))
        return pg_fail_resultset(error::client_error{"invalid savepoint name (use non-empty alphanumeric/underscore, max 63)"});
    std::string sql = "RELEASE SAVEPOINT " + pg_quote_identifier(std::string(name));
    return execute(std::string_view(sql));
}

inline pg_reply_awaiter<resultset>
Transaction::execute_file(const std::filesystem::path &file_path) {
    return pg_reply_awaiter<resultset>{[this, path = file_path](pg_coro_complete<resultset> complete) mutable {
        try {
            if (!std::filesystem::exists(path)) {
                complete(::qb::pg::Reply<resultset>::failure(error::query_error("SQL file not found: " + path.string())));
                return;
            }
            std::ifstream file(path, std::ios::binary); // every octet: in text mode, Windows drops a CR and ends at a 0x1A
            if (!file.is_open()) {
                complete(::qb::pg::Reply<resultset>::failure(error::query_error("Cannot open SQL file: " + path.string())));
                return;
            }
            std::stringstream buffer;
            buffer << file.rdbuf();
            std::string sql_query = buffer.str();
            this->execute(
                std::string_view(sql_query),
                [complete](Transaction &, resultset rs) mutable { complete(::qb::pg::Reply<resultset>::success(rs.deep_snapshot())); },
                [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<resultset>::failure(e)); });
        } catch (std::exception const &e) {
            complete(::qb::pg::Reply<resultset>::failure(error::query_error("Error reading SQL file: " + std::string(e.what()))));
        }
    }};
}

inline pg_reply_awaiter<PreparedQuery>
Transaction::prepare_file(std::string_view query_name, const std::filesystem::path &file_path, type_oid_sequence types) {
    return pg_reply_awaiter<PreparedQuery>{[this, qn = std::string(query_name), path = file_path,
                                            t = std::move(types)](pg_coro_complete<PreparedQuery> complete) mutable {
        try {
            if (!std::filesystem::exists(path)) {
                complete(::qb::pg::Reply<PreparedQuery>::failure(error::query_error("SQL file not found: " + path.string())));
                return;
            }
            std::ifstream file(path, std::ios::binary); // every octet: in text mode, Windows drops a CR and ends at a 0x1A
            if (!file.is_open()) {
                complete(::qb::pg::Reply<PreparedQuery>::failure(error::query_error("Cannot open SQL file: " + path.string())));
                return;
            }
            std::stringstream buffer;
            buffer << file.rdbuf();
            std::string sql_query = buffer.str();
            this->prepare(
                std::string_view(qn), std::string_view(sql_query), std::move(t),
                [complete](Transaction &, PreparedQuery const &pq) mutable {
                    complete(::qb::pg::Reply<PreparedQuery>::success(PreparedQuery{pq}));
                },
                [complete](error::db_error const &e) mutable { complete(::qb::pg::Reply<PreparedQuery>::failure(e)); });
        } catch (std::exception const &e) {
            complete(::qb::pg::Reply<PreparedQuery>::failure(error::query_error("Error reading SQL file: " + std::string(e.what()))));
        }
    }};
}

inline pg_reply_awaiter<void>
Transaction::notify(std::string_view channel, std::string_view payload) {
    return pg_try_build_and_execute_void_sql(this, [channel, payload] { return build_notify_sql(channel, payload); });
}

inline pg_reply_awaiter<void>
Transaction::listen(std::string_view channel) {
    return pg_subscription_sql(this, subscription_change::listen, channel, [channel] { return build_listen_sql(channel); });
}

inline pg_reply_awaiter<void>
Transaction::unlisten(std::string_view channel) {
    return pg_subscription_sql(this, subscription_change::unlisten, channel, [channel] { return build_unlisten_sql(channel); });
}

inline pg_reply_awaiter<void>
Transaction::unlisten_all() {
    return pg_subscription_sql(this, subscription_change::unlisten_all, {}, [] { return std::string(build_unlisten_all_sql()); });
}

/// An abandoned block's end (end_abandoned_block_()), queued at the destruction: ROLLBACK, sent at its turn only while its
/// record says that block lives (StreamStatement); nothing pushed onto a session that has ended. True when queued (QB-1283).
inline bool
rollback_abandoned_block(Transaction &root, std::shared_ptr<block_watch> const &block) noexcept {
    if (!root.is_connection_usable())
        return false;
    try {
        root.push_transaction(
            std::unique_ptr<Transaction>(new StreamStatement(&root, "ROLLBACK", block, [](Reply<resultset> &&) {}, block->unit)));
        return true;
    } catch (...) { // an allocation failure: the block stays open, as it would have without its end
        return false;
    }
}

/// The count of the BEGINs queued (hook_note_block_begin()) given back for one record, once: by its BEGIN node's end or by its
/// abandonment before that BEGIN's turn, whichever comes first -- the record holds it until then (Huly QB-1283).
inline void
give_back_begin(Transaction &tr, block_watch &watch) noexcept {
    if (std::exchange(watch.counted, false))
        tr.hook_note_block_begin(-1, hook_key{});
}

/// The statement `op()` queues while the connection lives -- `alive`, its liveness, held by value by the coroutine that
/// awaits it --, else the refusal every statement gets once its connection is gone, the connection untouched: what a
/// coroutine of this module awaits after a resumption (Huly QB-1283).
template <typename T, typename Op>
[[nodiscard]] pg_reply_awaiter<T>
while_alive(liveness const &alive, Op &&op) {
    if (alive.finished())
        return pg_fail<T>(pg_not_connected_error());
    return std::forward<Op>(op)();
}

/// What a coroutine of this module answers for the statement it waited on, resumed: `err`, that statement's failure --
/// unless its connection was destroyed meanwhile (`alive`, held by value), then the refusal every statement gets once its
/// connection is gone, whatever the session's end told that statement. One answer for a destroyed connection, wherever
/// the frame waited: its BEGIN (sent, or dropped at its turn), a FETCH, its body (its abort), its COMMIT (Huly QB-1283).
[[nodiscard]] inline error::db_error
resumed_error(liveness const &alive, error::db_error err) {
    if (alive.finished() && err.sqlstate != ::qb::pg::sqlstate::transaction_resolution_unknown)
        return pg_not_connected_error(); // a block's end in doubt stays so: the refusal would say it never left (QB-1283)
    return err;
}

/// What a statement that would end a block lost with its session is told -- a COMMIT, an END, a PREPARE TRANSACTION on
/// a later session before any BEGIN there --: refused, never sent; nothing of that block was committed. The words name the
/// last block of the session and what was done in it: a COMMIT that left before its BEGIN, in the string that opened it
/// (`COMMIT; BEGIN; ...`), ended another, and a statement behind its ROLLBACK (`ROLLBACK; INSERT ...`) was not in it. The
/// family of pg_not_connected_error() (QB-1283).
[[nodiscard]] inline error::connection_error
pg_block_lost_error() {
    return error::connection_error(
        "transaction block lost with its session; query rejected (nothing done in that block, the last one of the session, was committed)");
}

/// A block's end that left the client and whose answer the session's end took -- a COMMIT, an END, a PREPARE
/// TRANSACTION --: its outcome is unknown. The value answers "may it have been processed": yes, maybe -- SQLSTATE 08007
/// transaction_resolution_unknown, as the SQL standard names it --; the text names the cause (`cause`) and what may
/// exist: the transaction committed, or prepared and waiting for COMMIT PREPARED / ROLLBACK PREPARED; or the block itself,
/// where the string in flight may have opened one or committed what it did (open_in_doubt: no COMMIT is named, none may
/// have left) (Huly QB-1283).
[[nodiscard]] inline error::db_error
pg_end_in_doubt_error(std::string_view cause, plain_end how) {
    return error::db_error{
        std::string{cause}
            + (how == plain_end::open_in_doubt
                   ? ": the statements in flight when the session ended may have opened a transaction block, lost with it, or may "
                     "have been committed (their outcome is unknown)"
               : how == plain_end::prepare_in_doubt
                   ? ": the block's PREPARE TRANSACTION left the client and its answer was lost with the session -- the "
                     "prepared transaction may exist on the server (its outcome is unknown)"
                   : ": the block's COMMIT left the client and its answer was lost with the session -- the transaction may "
                     "have been committed (its outcome is unknown)"),
        "ERROR",
        "08007",
        {}
    };
}

/// What a unit is told of a block lost with its session: nothing (none), the refusal 3.3.0 told -- its end never left
/// the client --, or its outcome unknown -- its COMMIT or PREPARE TRANSACTION left and was never answered (QB-1283).
[[nodiscard]] inline std::optional<error::db_error>
lost_block_failure(plain_end how) {
    if (how == plain_end::none)
        return std::nullopt;
    if (how == plain_end::lost)
        return error::db_error{pg_not_connected_error()};
    return pg_end_in_doubt_error("database disconnected", how);
}

/// The doubt a watched block's end carries: none unless its end left the client unanswered.
[[nodiscard]] inline plain_end
doubt_of(block_watch::end_type how) noexcept {
    return how == block_watch::end_type::commit_in_doubt    ? plain_end::commit_in_doubt
           : how == block_watch::end_type::prepare_in_doubt ? plain_end::prepare_in_doubt
                                                            : plain_end::none;
}
/// The doubt of a watched block whose string was answered by a COMMIT's or a PREPARE TRANSACTION's tag (`noted`), the
/// ReadyForQuery that would say whether it ended the block, or chained another, not read (Huly QB-1283).
[[nodiscard]] inline plain_end
noted_doubt_of(block_watch::end_type noted) noexcept {
    return noted == block_watch::end_type::committed  ? plain_end::commit_in_doubt
           : noted == block_watch::end_type::prepared ? plain_end::prepare_in_doubt
                                                      : plain_end::none;
}
/// What a session's end finds of its blocks: the end the query in flight carries, and the plain block it leaves.
struct ends_found {
    plain_end in_flight = plain_end::none, open = plain_end::none;

    friend bool operator==(ends_found const &, ends_found const &) = default;
};
/// What a session's end leaves of a watched block: lost -- its end never sent --, or in doubt -- its COMMIT or PREPARE
/// TRANSACTION sent and never answered (`in_flight`) -- (Huly QB-1283).
[[nodiscard]] inline block_watch::end_type
end_of_session(plain_end in_flight) noexcept {
    return in_flight == plain_end::none               ? block_watch::end_type::lost
           : in_flight == plain_end::prepare_in_doubt ? block_watch::end_type::prepare_in_doubt
                                                      : block_watch::end_type::commit_in_doubt;
}
/// And back: how a watched block's end reads as a session's end -- none when that end was not the session's.
[[nodiscard]] inline plain_end
session_end_of(block_watch::end_type how) noexcept {
    return how == block_watch::end_type::lost ? plain_end::lost : doubt_of(how);
}

/// How a statement ends the transaction block (Huly QB-1283).
enum class txn_end : std::uint8_t { none, commit, commit_chain, prepare, rollback, rollback_chain };

/// How the characters of a string's client encoding are cut, where one of them may hold a byte under 0x80 after its first
/// -- a backslash, a letter, a digit --: PostgreSQL's client-only encodings (pg_wchar.h, after PG_ENCODING_BE_LAST), by
/// libpq's PQmblen. sjis (SJIS, SHIFT_JIS_2004): 0xA1..0xDF stands alone, any other byte above 0x7F leads two; two (BIG5,
/// GBK, UHC): a byte above 0x7F leads two; gb18030: two, four when the second is a digit; johab: 0x8F leads three, any
/// other byte above 0x7F two. Every other encoding keeps all the bytes of such a character above 0x7F (ascii_safe).
enum class scan_encoding : std::uint8_t { ascii_safe, sjis, two, gb18030, johab };

/// What a string is read with: standard_conforming_strings (off: a backslash escapes in '') and the client encoding --
/// the two settings that change where the server's scanner ends a literal.
struct scan_settings {
    bool          scs      = true;
    scan_encoding encoding = scan_encoding::ascii_safe;
};

/// A simple query's text read token by token as PostgreSQL's scanner reads it -- blanks; `--` comments to a newline (\n
/// or \r) and nested `/* */` ones; '' and E'' strings (a backslash escapes in E'', and in '' when
/// standard_conforming_strings is off), U&'' B'' X'' N'' strings, each continued past a newline by a next '' in its own
/// mode (scan.l's quotecontinue), "" and U&"" identifiers, $tag$ dollar quotes --, keywords folded ASCII only whatever the
/// program's locale, a byte above 0x7F continuing an identifier as it does there; and split into statements as its
/// grammar splits the one Query message the string is sent in (gram.y): a `;` ends one outside parentheses and outside the
/// BEGIN ATOMIC ... END body of a CREATE [OR REPLACE] FUNCTION / PROCEDURE. The body opens at the two tokens BEGIN ATOMIC
/// and closes at the END that stands where one of its statements would begin -- after ATOMIC, after a `;` of the body --,
/// where no statement begins with END (BEGIN and END are statements at the top level only) and no label stands: an `end`
/// or a `case` anywhere else in it is a CASE's own or a name. What decides how a string ends a block, statement by
/// statement (Huly QB-1283).
struct sql_scan {
    enum class tok : std::uint8_t { end, semicolon, word, string, other };
    std::string_view sql;
    bool             scs      = true; ///< standard_conforming_strings: a backslash escapes nothing in ''
    scan_encoding    encoding = scan_encoding::ascii_safe;
    std::string_view text{}; ///< the last word's text
    /// The statement being read -- of the string, or of a body --: its first identifiers (c, o, r, f, p for CREATE, OR,
    /// REPLACE, FUNCTION, PROCEDURE; 0 for any other), how many, the parentheses, the bodies open around it, and whether
    /// the next token is its first inside a body.
    unsigned idents = 0;
    char     ids[4] = {};
    unsigned parens = 0, begins = 0;
    bool     body_start = false;

    static bool
    blank(char c) noexcept {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    }
    static bool
    ident_start(unsigned char c) noexcept {
        return ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || c == '_' || c >= 0x80;
    }
    static bool
    ident_cont(unsigned char c) noexcept {
        return ident_start(c) || (c >= '0' && c <= '9') || c == '$';
    }
    /// `word` is the keyword `upper`, ASCII case folded as PostgreSQL folds a keyword.
    static bool
    is(std::string_view word, std::string_view upper) noexcept {
        if (word.size() != upper.size())
            return false;
        for (std::size_t at = 0; at < word.size(); ++at) {
            const char c = word[at];
            if ((c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c) != upper[at])
                return false;
        }
        return true;
    }
    /// How many bytes the character at sql[at] takes in the client encoding, the string's end left to the caller: those
    /// after its first belong to it, whatever they read as -- no quote, no backslash, no letter of a keyword or of a prefix
    /// --, as the server reads it after converting the string to its own encoding.
    [[nodiscard]] std::size_t
    char_at(std::size_t at) const noexcept {
        const auto c = static_cast<unsigned char>(sql[at]);
        if (c < 0x80 || encoding == scan_encoding::ascii_safe)
            return 1;
        if (encoding == scan_encoding::sjis)
            return c >= 0xA1 && c <= 0xDF ? 1 : 2;
        if (encoding == scan_encoding::gb18030)
            return at + 1 < sql.size() && sql[at + 1] >= '0' && sql[at + 1] <= '9' ? 4 : 2;
        return encoding == scan_encoding::johab && c == 0x8F ? 3 : 2;
    }
    /// Where the identifier that goes on at sql[at] ends.
    [[nodiscard]] std::size_t
    ident_end(std::size_t at) const noexcept {
        while (at < sql.size() && ident_cont(static_cast<unsigned char>(sql[at])))
            at += char_at(at);
        return std::min(at, sql.size());
    }
    void
    skip_blanks_and_comments() noexcept {
        for (;;) {
            while (!sql.empty() && blank(sql.front()))
                sql.remove_prefix(1);
            if (sql.size() >= 2 && sql[0] == '-' && sql[1] == '-') {
                sql.remove_prefix(std::min(comment_end(0) + 1, sql.size()));
            } else if (sql.size() >= 2 && sql[0] == '/' && sql[1] == '*') {
                std::size_t depth = 1, at = 2;
                while (at < sql.size() && depth != 0) {
                    if (at + 1 < sql.size() && sql[at] == '/' && sql[at + 1] == '*') {
                        ++depth;
                        at += 2;
                    } else if (at + 1 < sql.size() && sql[at] == '*' && sql[at + 1] == '/') {
                        --depth;
                        at += 2;
                    } else {
                        at += char_at(at);
                    }
                }
                sql.remove_prefix(std::min(at, sql.size()));
            } else {
                return;
            }
        }
    }
    /// A `--` comment from sql[at]: where its newline is, or the end.
    [[nodiscard]] std::size_t
    comment_end(std::size_t at) const noexcept {
        while (at < sql.size() && sql[at] != '\n' && sql[at] != '\r')
            at += char_at(at);
        return std::min(at, sql.size());
    }
    /// scan.l's quotecontinue past a closing quote at sql[at - 1]: blanks and `--` comments without a newline, a newline,
    /// then blanks and `--` comments each ending in a newline, then a quote -- the same literal goes on from it, in its
    /// mode. Where that quote is, or npos.
    [[nodiscard]] std::size_t
    continuation(std::size_t at) const noexcept {
        while (at < sql.size() && (sql[at] == ' ' || sql[at] == '\t' || sql[at] == '\f' || sql[at] == '\v' || sql.substr(at, 2) == "--"))
            at = sql[at] == '-' ? comment_end(at) : at + 1;
        if (at >= sql.size() || (sql[at] != '\n' && sql[at] != '\r'))
            return std::string_view::npos;
        for (++at; at < sql.size() && (blank(sql[at]) || sql.substr(at, 2) == "--");) {
            if (sql[at] != '-') {
                ++at;
            } else if ((at = comment_end(at)) < sql.size()) {
                ++at; // a comment here ends in its newline
            }
        }
        return at < sql.size() && sql[at] == '\'' ? at : std::string_view::npos;
    }
    /// A quoted token whose opening `quote` is sql[at]: a doubled quote stays inside; `backslash`, \ escapes the next byte;
    /// a '' literal continued past a newline goes on in the same mode.
    void
    skip_quoted(std::size_t at, char quote, bool backslash) noexcept {
        const bool plain = !backslash && encoding == scan_encoding::ascii_safe; // nothing in it but its quote is read
        for (++at; at < sql.size();) {
            if (plain && (at = sql.find(quote, at)) == std::string_view::npos)
                break;
            if (sql[at] == quote) {
                if (at + 1 < sql.size() && sql[at + 1] == quote)
                    at += 2;
                else if (const auto next = quote == '\'' ? continuation(at + 1) : std::string_view::npos; next != std::string_view::npos)
                    at = next + 1; // past the continuation's opening quote
                else
                    break;
            } else if (backslash && sql[at] == '\\') {
                at += at + 1 < sql.size() ? 1 + char_at(at + 1) : 1;
            } else {
                at += char_at(at);
            }
        }
        at = std::min(at, sql.size());
        sql.remove_prefix(std::min(at + 1, sql.size()));
    }
    /// A word; `first`, it is the first token of a body's statement: an END there is the body's own, and nowhere else (the
    /// grammar's body is statements each closed by `;`, then END; a statement begins with END at the top level only). Else
    /// the statement's first four identifiers say whether it is a CREATE [OR REPLACE] FUNCTION / PROCEDURE, whose body opens
    /// at BEGIN followed by ATOMIC, the grammar's two tokens: a BEGIN alone (a routine or a type named begin) opens none,
    /// nor does the pair inside parentheses (a parameter named begin of a type named atomic). A body's statement is read the
    /// same way: the grammar takes a routine's definition there, a body in it (the server then refuses the outer
    /// definition, 0A000, once the whole string is parsed).
    void
    identifier(std::string_view word, bool first) noexcept {
        if (first && is(word, "END")) {
            --begins;
            return;
        }
        if (idents == 0)
            ids[0] = ids[1] = ids[2] = ids[3] = '\0';
        if (idents < sizeof(ids))
            ids[idents] = is(word, "CREATE")      ? 'c'
                          : is(word, "OR")        ? 'o'
                          : is(word, "REPLACE")   ? 'r'
                          : is(word, "FUNCTION")  ? 'f'
                          : is(word, "PROCEDURE") ? 'p'
                                                  : '\0';
        ++idents;
        const bool routine =
            ids[0] == 'c' && (ids[1] == 'f' || ids[1] == 'p' || (ids[1] == 'o' && ids[2] == 'r' && (ids[3] == 'f' || ids[3] == 'p')));
        if (!routine || parens != 0 || !is(word, "BEGIN") || !atomic_follows())
            return;
        skip_blanks_and_comments();
        sql.remove_prefix(6); // ATOMIC
        ++begins;
        idents     = 0;
        body_start = true;
    }
    /// Whether the next token is the word ATOMIC, past blanks and comments; nothing is consumed.
    [[nodiscard]] bool
    atomic_follows() const noexcept {
        sql_scan look{sql, scs, encoding};
        look.skip_blanks_and_comments();
        return is(look.sql.substr(0, look.ident_end(0)), "ATOMIC");
    }
    tok
    next() noexcept {
        skip_blanks_and_comments();
        if (sql.empty())
            return tok::end;
        const bool first = std::exchange(body_start, false);
        const auto c     = static_cast<unsigned char>(sql.front());
        if (c == ';') {
            sql.remove_prefix(1);
            if (parens != 0) // inside parentheses (a rule's actions): not the statement's end
                return tok::other;
            idents = 0;
            if (begins == 0)
                return tok::semicolon;
            body_start = true; // a statement of a routine's body ends: the next token begins one, or is the body's END
            return tok::other;
        }
        if (c == '(' || c == ')') {
            parens = c == '(' ? parens + 1 : parens - (parens > 0 ? 1 : 0);
            sql.remove_prefix(1);
            return tok::other;
        }
        if (c == '\'') {
            skip_quoted(0, '\'', !scs);
            return tok::string;
        }
        if (c == '"') {
            skip_quoted(0, '"', false);
            return tok::other;
        }
        if (c == '$') {
            std::size_t at = 1;
            if (at < sql.size() && ident_start(static_cast<unsigned char>(sql[at])))
                while (at < sql.size() && sql[at] != '$' && ident_cont(static_cast<unsigned char>(sql[at])))
                    at += char_at(at);
            if (at < sql.size() && sql[at] == '$') { // $tag$ ... $tag$
                const auto delimiter = sql.substr(0, at + 1);
                for (++at; at < sql.size() && (sql[at] != '$' || !sql.substr(at).starts_with(delimiter));)
                    at = encoding == scan_encoding::ascii_safe ? std::min(sql.find('$', at + 1), sql.size()) : at + char_at(at);
                sql.remove_prefix(at < sql.size() ? at + delimiter.size() : sql.size());
                return tok::string;
            }
            sql.remove_prefix(std::min(at, sql.size())); // a parameter `$1`, or a lone `$`
            return tok::other;
        }
        if (ident_start(c)) {
            const std::size_t n    = ident_end(0);
            const auto        word = sql.substr(0, n);
            if (n == 1 && n < sql.size() && sql[n] == '\'' && (is(word, "E") || is(word, "B") || is(word, "X") || is(word, "N"))) {
                skip_quoted(n, '\'', is(word, "E") || (!scs && is(word, "N")));
                return tok::string;
            }
            if (n == 1 && is(word, "U") && n + 1 < sql.size() && sql[n] == '&' && (sql[n + 1] == '\'' || sql[n + 1] == '"')) {
                const char quote = sql[n + 1];
                skip_quoted(n + 1, quote, false);
                return quote == '\'' ? tok::string : tok::other;
            }
            text = word;
            sql.remove_prefix(n);
            identifier(word, first);
            return tok::word;
        }
        if (c >= '0' && c <= '9') {
            std::size_t n = 1;
            while (n < sql.size() && (ident_cont(static_cast<unsigned char>(sql[n])) || sql[n] == '.'))
                n += char_at(n);
            sql.remove_prefix(std::min(n, sql.size()));
            return tok::other;
        }
        sql.remove_prefix(1);
        return tok::other;
    }
    /// The rest of the statement, through its `;`.
    void
    finish_statement() noexcept {
        for (tok t = next(); t != tok::end && t != tok::semicolon; t = next()) {
        }
    }
    struct verdict {
        txn_end end    = txn_end::none;
        bool    begins = false; ///< BEGIN, START TRANSACTION: it opens a block
        bool    empty  = true;  ///< no statement was left in the string
    };
    /// One statement -- its leading keywords decide --, read through its `;`. COMMIT PREPARED, ROLLBACK PREPARED and
    /// ROLLBACK TO end no block of this session; AND CHAIN opens the next one; PREPARE TRANSACTION is followed by a string
    /// constant, `PREPARE name AS ...` prepares a statement.
    verdict
    statement() noexcept {
        verdict v;
        tok     t = next();
        while (t == tok::semicolon) // empty statements
            t = next();
        if (t == tok::end)
            return v;
        v.empty = false;
        if (t != tok::word) {
            finish_statement();
            return v;
        }
        const auto first = text;
        if (is(first, "COMMIT") || is(first, "END")) {
            v.end = txn_end::commit;
        } else if (is(first, "ROLLBACK") || is(first, "ABORT")) {
            v.end = txn_end::rollback;
        } else if (is(first, "BEGIN")) {
            v.begins = true;
            finish_statement();
            return v;
        } else if (is(first, "START") || is(first, "PREPARE")) {
            const bool start = is(first, "START");
            t                = next();
            if (t == tok::word && is(text, "TRANSACTION")) {
                if (start) {
                    v.begins = true;
                } else {
                    t = next();
                    if (t == tok::string)
                        v.end = txn_end::prepare;
                }
            }
            if (t != tok::end && t != tok::semicolon)
                finish_statement();
            return v;
        } else {
            finish_statement();
            return v;
        }
        bool and_seen = false, no_seen = false;
        for (t = next(); t != tok::end && t != tok::semicolon; t = next()) {
            if (t != tok::word)
                continue;
            if (is(text, "PREPARED") || (v.end == txn_end::rollback && is(text, "TO"))) {
                v.end = txn_end::none;
                finish_statement();
                return v;
            }
            if (is(text, "AND")) {
                and_seen = true;
                no_seen  = false;
            } else if (and_seen && is(text, "NO")) {
                no_seen = true;
            } else if (and_seen && is(text, "CHAIN") && !no_seen) {
                v.end = v.end == txn_end::commit ? txn_end::commit_chain : txn_end::rollback_chain;
            }
        }
        return v;
    }
};

/// The two settings the server reads a string with, as the session reported them (ParameterStatus); nothing where it never did.
struct reported_settings {
    std::optional<bool>          scs{};
    std::optional<scan_encoding> encoding{};
};

/// The name the server reports for a client encoding (its canonical one, whatever alias the session asked with), as the
/// rule its characters are cut by. A name this list does not hold reads ascii_safe: an encoding a later server adds
/// whose characters hold bytes under 0x80 is not read.
[[nodiscard]] inline scan_encoding
scan_encoding_of(std::string_view name) noexcept {
    const auto is = [name](std::string_view upper) {
        return sql_scan::is(name, upper);
    };
    return is("SJIS") || is("SHIFT_JIS_2004")     ? scan_encoding::sjis
           : is("BIG5") || is("GBK") || is("UHC") ? scan_encoding::two
           : is("GB18030")                        ? scan_encoding::gb18030
           : is("JOHAB")                          ? scan_encoding::johab
                                                  : scan_encoding::ascii_safe;
}

/// How the first statement of `sql` ends the block: its keywords come before any literal, none is skipped.
[[nodiscard]] inline txn_end
first_statement_end(std::string_view sql) noexcept {
    sql_scan scan{sql, true};
    return scan.statement().end;
}

/// How `query` ends a block before it opens one -- every statement of a simple query, a prepared statement's text, the
/// library's COMMIT and ROLLBACK --: none when it ends none, or opens one first (a BEGIN, a START TRANSACTION). What a
/// statement sent while the record of a block lost with its session is armed would end (refuse_lost_block_end_()). No
/// answer here is the safe one -- a string that ends nothing refused, or an end sent --: it is the server's reading of the
/// string with `read`, the settings the session reported when the string leaves. A prepared statement is one statement,
/// parsed when it was prepared: its leading keywords decide, which no setting changes. Not known here, nor to any
/// client: a setting a configuration reload changed under the session since its last answer -- the server reads the next
/// string with the new value and reports it at that string's end; a string whose reading depends on it is then read
/// with the old one.
[[nodiscard]] inline txn_end
string_ends_first(ISqlQuery const &query, scan_settings read) {
    const auto info = query.describe();
    if (info.kind == query_kind::commit)
        return txn_end::commit;
    if (info.kind == query_kind::rollback)
        return txn_end::rollback;
    if (info.kind == query_kind::execute)
        return first_statement_end(info.sql);
    if (info.kind != query_kind::simple)
        return txn_end::none;
    sql_scan scan{info.sql, read.scs, read.encoding};
    for (auto v = scan.statement(); !v.empty; v = scan.statement()) {
        if (v.begins)
            return txn_end::none;
        if (v.end != txn_end::none)
            return v.end;
    }
    return txn_end::none;
}

/// What a string in flight leaves at its session's end under one reading, its statements in order as the server runs
/// them (Huly QB-1283). `how`: an end it sent that may have ended something, and was never answered -- a PREPARE TRANSACTION
/// (prepare_in_doubt, whatever else the string holds), else a COMMIT, an END or, in a block, a COMMIT AND CHAIN reached with
/// work to end (commit_in_doubt): the block open before the string, or any statement since the last end that is not a BEGIN --;
/// none when no statement of it committed anything: no such end, or each one right behind a ROLLBACK or another end. A
/// later ROLLBACK takes nothing back from it: `INSERT; COMMIT; ROLLBACK` committed. The answer is in doubt, never "the
/// server committed": the module does not know which statement the server reached, nor whether one failed before the end.
/// `opens`: the last statement that ends or opens a block opens one -- BEGIN, START TRANSACTION, AND CHAIN where a block is
/// open (PostgreSQL refuses it elsewhere), the library's BEGIN --, the block open at the end, whose own end never left.
/// `begun`, read with it: a BEGIN of the string began that block where none was open, or one it was chained from: not the
/// block the string was sent in. A prepared statement is one statement: its first.
struct block_at_end {
    bool      opens = false, begun = false;
    plain_end how = plain_end::none;
};
/// `in_block`: a block was open before the string. `rolled_back`: it had failed, and the server answered the string's first
/// end ROLLBACK, whatever that end is: it committed nothing. `last`: where in the text the last statement begins that can
/// end or open a block (block_words); what follows it is not read.
[[nodiscard]] inline block_at_end
string_block_at_end(std::string_view sql, scan_settings read, bool one, bool in_block, bool rolled_back, std::size_t last) noexcept {
    sql_scan     scan{sql, read.scs, read.encoding};
    block_at_end left;
    bool         work = in_block; // what a COMMIT would end: the block open before the string, then the statements since an end
    while (sql.size() - scan.sql.size() <= last) {
        const auto v = scan.statement();
        if (v.empty)
            break;
        if (v.begins) {
            left.begun = left.begun || !in_block;
            left.opens = in_block = true;
        } else if (v.end == txn_end::none) {
            work = true;
        } else {
            if (std::exchange(rolled_back, false))
                ;
            else if (v.end == txn_end::prepare)
                left.how = plain_end::prepare_in_doubt;
            else if (work && left.how == plain_end::none
                     && (v.end == txn_end::commit || (v.end == txn_end::commit_chain && in_block))) // no chain elsewhere: refused
                left.how = plain_end::commit_in_doubt;
            work       = false;
            left.opens = in_block = in_block && (v.end == txn_end::commit_chain || v.end == txn_end::rollback_chain);
        }
        if (one)
            break;
    }
    return left;
}

/// What the statements of a text may do to a block, whatever the reading (Huly QB-1283). Under every reading a statement
/// begins at the text's start or right behind a `;`, and ends or opens a block by its first word, which no setting changes:
/// the text searched for `;` alone says what no reading of it can find, and a text without such a statement -- nearly every
/// one -- is read no further. More than any reading finds: a `;` inside a literal counts. A comment before the word ends
/// where every reading ends it; where that is not so (`any_second`, cuts_otherwise()), or would be read over and over, it stands
/// for every word.
struct block_words {
    bool        commits  = false; ///< COMMIT, END
    bool        prepares = false; ///< PREPARE
    bool        opens    = false; ///< BEGIN, START; an AND CHAIN opens a block in a block alone, lost as the one before it
    std::size_t last     = 0;     ///< where the last of them, or of ROLLBACK and ABORT, begins

    block_words(std::string_view sql, bool any_second) noexcept {
        std::size_t commented = 0;
        for (std::size_t from = 0; from < sql.size();) {
            std::size_t at = from;
            while (at < sql.size() && sql_scan::blank(sql[at]))
                ++at;
            sql_scan look{sql.substr(at)};
            if (!look.sql.empty() && (look.sql[0] == '-' || look.sql[0] == '/')) {
                look.skip_blanks_and_comments();
                const std::size_t skipped = sql.size() - at - look.sql.size();
                if (skipped != 0 && (any_second || (commented += skipped) > sql.size())) {
                    commits = prepares = opens = true;
                    last                       = sql.size();
                    return;
                }
            }
            note(look.sql, from);
            const auto next = sql.find(';', at);
            from            = next == std::string_view::npos ? sql.size() : next + 1;
        }
    }

private:
    void
    note(std::string_view sql, std::size_t from) noexcept {
        std::size_t n = 0;
        while (n < sql.size() && n < sizeof("ROLLBACK") && sql_scan::ident_cont(static_cast<unsigned char>(sql[n])))
            ++n;
        const auto word = sql.substr(0, n);
        const bool ends = sql_scan::is(word, "COMMIT") || sql_scan::is(word, "END");
        if (sql_scan::is(word, "BEGIN") || sql_scan::is(word, "START")) {
            opens = true;
        } else if (sql_scan::is(word, "PREPARE")) {
            prepares = true;
        } else if (ends || sql_scan::is(word, "ROLLBACK") || sql_scan::is(word, "ABORT")) {
            commits = commits || ends;
        } else {
            return;
        }
        last = from;
    }
};

/// Whether a server that cuts the characters of `sql` by `rule` may read it otherwise than byte by byte (Huly QB-1283).
/// Not when it refuses the string for its bytes, and runs nothing of it: a character no server takes -- a first byte 0x80
/// or 0xFF, or, in sjis, 0xA0 or above 0xFC; a second under 0x40, so no quote, no blank and no `;` --, but where the server's
/// encoding is EUC_TW or MULE_INTERNAL (`any_second`), whose conversion from BIG5 takes any second byte. Nor where every
/// second byte reads the same behind a byte above 0x7F as inside a character: a letter, a digit, `_`, a byte above 0x7F. So
/// for a backslash and the few signs that stand beside it there; never for JOHAB, whose second bytes PostgreSQL takes above
/// 0x7F alone.
[[nodiscard]] inline bool
cuts_otherwise(std::string_view sql, scan_encoding rule, bool any_second) noexcept {
    const sql_scan chars{sql, true, rule};
    const auto     byte = [sql](std::size_t at) -> unsigned char {
        return at < sql.size() ? static_cast<unsigned char>(sql[at]) : 0;
    };
    any_second     = any_second && rule == scan_encoding::two;
    bool otherwise = false;
    for (std::size_t at = 0, n = 0; at < sql.size(); at += n) {
        n = chars.char_at(at);
        if (n == 1)
            continue;
        const unsigned char first = byte(at), second = byte(at + 1);
        if (first == 0x80 || first == 0xFF || (rule == scan_encoding::sjis && (first == 0xA0 || first > 0xFC)))
            return false;
        if (n == 4 ? byte(at + 2) < 0x81 || byte(at + 3) < '0' || byte(at + 3) > '9' : second < 0x40 && !any_second)
            return false;
        otherwise = otherwise || second == '$' || !sql_scan::ident_cont(second);
    }
    return otherwise;
}

/// The block a string in flight was sent in: none -- the session was idle --, a plain one, or one a unit or a stream
/// watches, whose record is that watch.
enum class block_before : std::uint8_t { none, plain, watched };

/// What `query`, sent and not answered, leaves at its session's end (Huly QB-1283): the end it may have run -- a COMMIT, an
/// END or a PREPARE TRANSACTION, string_block_at_end()'s `how` --, and the plain block open once it ran: the one a BEGIN of
/// it opened, lost -- in a watched block, the one a BEGIN opened behind that block's end, which no unit and no stream
/// watches --; else, sent in a plain block, that block, in doubt with the last end of the string, lost where it holds none.
/// Sent outside any block, a string that ended what it began leaves none, whether it ran or not: the doubt is its own, told
/// to it, and the next COMMIT has nothing to end. `rolled_back`: the block it was sent in had failed, and ended at the
/// string's first end, answered ROLLBACK (string_block_at_end()).
///
/// Whether a backslash escapes in '', and where a character ends, are the session's own words: `sent`, the two settings as the
/// server had reported them when the string was sent -- a server reads a string whole, with the values before what it sets.
/// One reading then, and its answer is exact. Where the server never reported standard_conforming_strings, a text that holds
/// a backslash is read with both values; where it never reported the client encoding, by each rule of scan_encoding that
/// cuts the text otherwise than byte by byte (cuts_otherwise()). A prepared statement is its first statement, which no
/// setting changes. Where two readings differ the answer is the one that tells less: in doubt before lost, and in doubt too
/// where one finds a block open at the end and another none (open_in_doubt) -- never a word that may be false. Not known here,
/// nor to any client: a value a configuration reload changed under the idle session, unreported until the end of the next
/// string, which the server reads with the new value. One walk gives both answers; none is made where no statement of the
/// text can end or open a block (block_words), nor once the answers tell as little as any could.
///
/// The text is read whole, whatever its size: it happens once, at the session's end, and a false "in doubt" costs a program
/// more -- it must read its data to know. A MiB costs 33 million instructions with a COMMIT at its end (2 ms on an Apple M4),
/// 137 million at the worst shape found, a `; commit` in the data of each row (9 ms), twice that where the server never
/// reported the setting; 4 to 5 million for rows alone.
[[nodiscard]] inline ends_found
string_ends_found(ISqlQuery const &query, block_before before, bool any_second, reported_settings sent, bool rolled_back) {
    const bool plain = before == block_before::plain && !rolled_back; // one was open: one is, or its end is in flight, by every reading
    const auto left  = [before, plain](block_at_end last) {
        const bool lost = last.opens ? before != block_before::watched || last.begun : plain && last.how == plain_end::none;
        return ends_found{last.how, lost ? plain_end::lost : before == block_before::plain ? last.how : plain_end::none};
    };
    const auto info = query.describe();
    if (info.kind == query_kind::begin)
        return left({true, before == block_before::none, plain_end::none});
    if (info.kind == query_kind::commit)
        return left({false, false, rolled_back || before == block_before::none ? plain_end::none : plain_end::commit_in_doubt});
    ends_found found = left({});
    if (info.kind != query_kind::simple && info.kind != query_kind::execute)
        return found;
    const block_words words{info.sql, any_second};
    // The most the readings can add up to: the end the words allow, and of the block at the end the greater doubt.
    const plain_end  end    = words.prepares ? plain_end::prepare_in_doubt : words.commits ? plain_end::commit_in_doubt : plain_end::none;
    const plain_end  opened = words.opens && !plain ? plain_end::open_in_doubt : plain_end::none;
    const ends_found least{end, std::max(opened, left({false, false, end}).open)};
    const bool       one    = info.kind == query_kind::execute;
    bool             walked = false;
    const auto       read   = [&](bool on, scan_encoding encoding) {
        const ends_found here = left(string_block_at_end(info.sql, {on, encoding}, one, before != block_before::none, rolled_back, words.last));
        const bool       both = !std::exchange(walked, true) || (found.open == plain_end::none) == (here.open == plain_end::none);
        found.in_flight       = std::max(found.in_flight, here.in_flight);
        found.open            = std::max({found.open, here.open, both ? plain_end::none : plain_end::open_in_doubt});
        return found == least;
    };
    if (found == least)
        return found;
    const bool both_values = !one && !sent.scs && info.sql.find('\\') != std::string_view::npos;
    const auto by          = [&](scan_encoding rule) { // true: nothing more to learn
        return read(sent.scs.value_or(true), rule) || (both_values && read(false, rule));
    };
    if (by(sent.encoding.value_or(scan_encoding::ascii_safe)) || one || sent.encoding)
        return found;
    for (const auto rule : {scan_encoding::sjis, scan_encoding::two, scan_encoding::gb18030})
        if (cuts_otherwise(info.sql, rule, any_second) && by(rule))
            break;
    return found;
}

} // namespace qb::pg::detail
