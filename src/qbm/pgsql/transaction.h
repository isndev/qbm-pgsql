/**
 * @file transaction.h
 * @brief PostgreSQL transaction management for the QB Actor Framework
 *
 * This file implements comprehensive transaction management for PostgreSQL databases
 * within the QB Actor Framework. It provides a modern, fluent interface for
 * database operations including:
 *
 * - Transaction control (begin, commit, rollback)
 * - Savepoint creation and management
 * - SQL query execution with callback handling
 * - Prepared statement support with parameter binding
 * - Asynchronous operation support with completion callbacks
 * - Result handling and error management
 *
 * The implementation uses template methods to provide type safety and flexibility when working with database
 * operations. The Transaction class serves as a base class that provides a fluent API allowing operations to be
 * chained together in a natural, readable syntax.
 *
 * Key features:
 * - Fluent interface for chaining database operations
 * - Comprehensive error handling and reporting
 * - Support for nested transactions via savepoints
 * - Typed parameter binding for prepared statements
 * - Callback-based asynchronous result processing
 *
 * @see qb::pg::detail::ISqlQuery
 * @see qb::pg::detail::result_impl
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <concepts>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <queue>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <qb/io/async.h>

#include "./ended_callables.h"
#include "./pg_awaiter.h"
#include "./queries.h"
#include "./result_impl.h"
#include "./resultset.h"

namespace qb::pg::detail {
using namespace qb::pg;

/**
 * @brief Told of each queued query `Transaction::fail_all_pending` fails (Huly QB-115)
 *
 * The connection passes one when it drains its queue on a disconnect, so a query that
 * completes without a round trip is still counted in `database::stats()` and reported to its
 * `on_query_complete` hook. Called before the query's own error callback.
 */
class drained_query_observer {
public:
    /**
     * @brief One drained query
     *
     * @param query The query being failed
     * @param err The error it is failed with
     */
    virtual void on_drained_query(ISqlQuery const &query, error::db_error const &err) noexcept = 0;

    /// Before a drained node runs its fluent callback, restore the error it reads (Huly QB-1284).
    virtual void
    hook_drained_node(hook_key) noexcept {}

protected:
    ~drained_query_observer() = default;
};

/**
 * @brief Base class for database transaction operations
 *
 * The Transaction class provides the core functionality for managing
 * database transactions, including:
 * - Starting and ending transactions
 * - Creating and managing savepoints
 * - Executing SQL queries and prepared statements
 * - Handling success and error callbacks
 *
 * It uses a fluent interface to allow chaining operations together
 * in a natural and readable syntax.
 */
class Transaction;
/// What a session's end tells its statements: the client's end, the link's loss. Made with the process's first connection
/// and never destroyed -- a connection in static storage ends after what is --: no text is made between a session's end and
/// its queue being told, where an allocation refused left it untold (Huly QB-1283).
struct end_words {
    error::connection_error by_client{"database disconnected by client"};
    error::client_error     lost{"database disconnected"};
    error::db_error         rolled_back{"rollback processed due to a query failure"};
    error::db_error         savepoint_rolled_back{"savepoint rollback processed due to a query failure"};

    [[nodiscard]] static end_words const &
    get() {
        static end_words const &words = *new end_words{};
        return words;
    }
};

class liveness;     // a connection's liveness: defined after Transaction, at the end of this file
class liveness_key; // the key to its accessors: defined beside it
/// An await()'s record of its own window (Huly QB-1283): a frame on the await()'s stack, linked on the connection's
/// root while it pumps. A failure written on the awaiting node meanwhile -- the drain's, the server's, a refusal's -- is
/// recorded in it at that moment -- the first one, the cause; nothing written later in the same loop turn (a link's
/// install, the session's start, a nested await()'s exit, a hook's restoration, a callback's refused push) touches a
/// record. What the await() waits on may be destroyed under it: the frame then says so, and the await() reads nothing
/// of it again (`gone`).
struct await_frame {
    /// What ended the frame while its await() pumped: nothing; its node, destroyed by its completion (a block popped);
    /// the connection, destroyed (a hook the texts allow to destroy it). Either way it is out of the list.
    enum class gone_t : std::uint8_t { no, node_completed, connection_destroyed };
    Transaction const             *node   = nullptr;
    await_frame                   *prev   = nullptr;
    bool                           failed = false;
    gone_t                         gone   = gone_t::no;
    std::optional<error::db_error> error;

    // A completed node leaves its last error in the outermost wait that needs it (Huly QB-1284).
    [[nodiscard]] error::db_error
    take_failure() noexcept {
        if (error)
            return std::move(*error);
        auto const *owner = prev;
        while (!owner->error)
            owner = owner->prev;
        return copy_error(*owner->error);
    }
};

/// One transaction block a unit of work opened -- `with_transaction`'s, `query_stream`'s own --, and what the server said
/// of it. Armed by that unit's own BEGIN when that BEGIN OPENED the block (no block was open before its tag), kept by the
/// connection while the block is open, updated by the messages of the statements that run in it, let go where the block
/// ends. The unit decides on THIS record at a sync point, never on the connection's status when its coroutine happens to
/// run: by then the block may have ended and another unit begun one of its own (Huly QB-1283).
struct block_watch {
    enum class state_type : std::uint8_t { queued, open, failed, ended }; // queued: not opened (yet)
    /// How it ended: by a statement the server accepted (COMMIT, ROLLBACK, PREPARE TRANSACTION); against the statement meant
    /// to end it (an ERROR, a COMMIT answered ROLLBACK); by the session's end, its end never sent or sent unanswered (doubt).
    enum class end_type : std::uint8_t { none, committed, rolled_back, prepared, failed, lost, commit_in_doubt, prepare_in_doubt };
    state_type state      = state_type::queued;
    end_type   how        = end_type::none; ///< once ended
    end_type   chained    = end_type::none; ///< how it ended where an AND CHAIN, seen, opened the block recorded since: the first one's
    end_type   noted      = end_type::none; ///< a COMMIT / ROLLBACK / PREPARE TRANSACTION tag since the last ReadyForQuery (block_tag_())
    bool       not_opened = false;          ///< its BEGIN not sent: a block was open (not this unit's), or its stream gone
    /// Block ends counted (block_ends_now()) at its BEGIN's turn, a stream's guest's at its entry: its block lives while equal.
    std::uint64_t                  ends_at_turn = ~std::uint64_t{0};
    bool                           counted      = false;   ///< its BEGIN's node took a count of the BEGINs queued, not given back
    std::uint32_t                  seats        = 0;       ///< the streams holding a seat in the streams' block it records
    bool                           abandoned    = false;   ///< its owner is gone: the connection ends the block
    Transaction                   *root         = nullptr; ///< the connection, while it holds its BEGIN's node or the record armed
    std::optional<error::db_error> error{};                ///< the last error a statement of the block was answered
    bool unit = false; ///< a unit's (with_transaction): abandoned, its ROLLBACK ends the block it names then, chained or not
    /// Open on the server, sound or failed: the connection keeps it.
    [[nodiscard]] bool
    live() const noexcept {
        return state == state_type::open || state == state_type::failed;
    }
};
class Transaction : public ended_callable {
protected:
    Transaction                             *_parent{nullptr}; ///< Parent transaction (for nested transactions)
    std::queue<std::unique_ptr<Transaction>> _sub_commands;    ///< Queue of sub-transactions
    std::queue<std::unique_ptr<ISqlQuery>>   _queries;         ///< Queue of SQL queries to execute
    PreparedQueryStorage                    &_query_storage;   ///< Storage for prepared queries
    bool                                     _result{true};    ///< Result status of the transaction
    error::db_error                          _error;           ///< Error message of the transaction
    result_impl                              _results;         ///< Last results of the transaction
    /// On the ROOT of a connection: what error() held when something a callback did -- a push refused on a handle that
    /// is down, a failure written up the chain -- first wrote over it; empty when nothing did. Only the root reserves it (Huly QB-1284).
    std::unique_ptr<std::optional<error::db_error>> _error_kept;
    /// Decides at its turn whether what it queued is sent (hook_at_its_turn()) (Huly QB-1283).
    bool _turn_check{false};
    /// Its end releases nothing of the application's (`ends_quietly_v` of what it keeps): it ends where it leaves the queue.
    bool _ends_quietly{false};

    /**
     * @brief Who owns the connection's error(): its own events, and of a callback only its connect*() and disconnect().
     * @details error() of a connection is written by the connection's own events -- a query's failure the server or
     *          the client reported, a loss, a disconnect(), an attempt's end, a run's end --, through own_error_().
     *          What anything else writes there -- a push refused once the handle is down, whoever made it; what a
     *          callback throws, written up the chain while its statement runs -- goes through keep_error_() first,
     *          which keeps the owner's word once. restore_error_() puts it back, at a session's END and nowhere
     *          else -- on a live session what a fluent callback threw is that block's failure, and stays --: before
     *          each callback of the drain, a drained query's or a fluent node's, and when the drain is over; before a
     *          hook is told and when it has returned; and where the connection reads error() to decide -- the link's
     *          teardown, a disconnect() that ends an attempt, the end of a run. So no callback the connection calls
     *          on an ended session is handed, or leaves behind, what another one wrote -- but a hook that destroyed
     *          the connection leaves nothing to put back, and nothing of it is read. An await() reports in its status
     *          what failed in its own window (await_frame); it leaves error() and the result as found where
     *          calling_back(), the connection's word at return if a session ended while it waited, as the connection
     *          left it if a session began meanwhile, error() as found if made while the connection is not ready, and
     *          otherwise resets both (see await()); a word put back keeps its reported mark. A statement refused with
     *          no session to end keeps its refusal until then: disconnect() on a connection that is idle or down puts
     *          nothing back. A callback that calls connect*() or disconnect() makes the connection speak: that is the
     *          owner's word from there. restore_error_chain() -- a savepoint's recovery, on a live session only --
     *          rewrites the nodes' error up to the root's: not a word of the connection, and no session's end (Huly
     *          QB-1283).
     */
    void
    keep_error_() noexcept {
        if (_error_kept && !*_error_kept) {
            _error_kept->emplace(std::move(_error));
            _kept_reported = _reported;
        }
    }
    void
    restore_error_() noexcept {
        if (_error_kept && *_error_kept) [[unlikely]] {
            _error = std::move(**_error_kept);
            _error_kept->reset();
            _reported = _kept_reported;
        }
    }
    void
    own_error_(error::db_error err) {
        _error = std::move(err);
        _error_kept->reset();
        _reported = false;
    }
    /// Records this node's failure -- its error() now, or `why` -- in every await() open on it that holds none
    /// (await_frame); a block remembers it (hook_failed()).
    void note_failure_() noexcept;
    void note_failure_(error::db_error const &why) noexcept;
    /// A failure was written on this node: a block (Begin) keeps an abort mark that nothing clears (Huly QB-1283).
    virtual void
    hook_failed(hook_key) noexcept {}
    /// Whether a failure of this node's subtree may stop here: a savepoint's cleanup recovers it (Huly QB-1283).
    [[nodiscard]] virtual bool
    hook_recovers(hook_key) const noexcept {
        return false;
    }
    /// Records `why` on this node and on every ancestor it fails -- up to the root, or to the first node that recovers
    /// it (a savepoint, inclusive) -- each in the await() frames open on it, and below the root in its error() too.
    void note_failure_up_(error::db_error const &why) noexcept;
    /// Whether this node's error() holds no cause: nothing was written on it.
    [[nodiscard]] bool holds_no_cause_() const noexcept;
    /// On the ROOT, the Database overrides it: the head of the await() frames open on the connection's nodes.
    [[nodiscard]] virtual await_frame **
    hook_await_frames(hook_key) noexcept {
        return nullptr;
    }
    /// On the ROOT, the Database overrides it: whether the connection is ready.
    [[nodiscard]] virtual bool
    hook_connection_ready(hook_key) const noexcept {
        return true;
    }
    /// On the ROOT, the Database overrides it: how many sessions of the connection have ended.
    [[nodiscard]] virtual std::uint64_t
    hook_sessions_ended(hook_key) const noexcept {
        return 0;
    }
    /// On the ROOT, the Database overrides it: how many transaction blocks the connection has seen end.
    [[nodiscard]] virtual std::uint64_t
    hook_block_ends(hook_key) const noexcept {
        return 0;
    }
    /// On the ROOT, the Database overrides it: how many sessions of the connection have begun (reached ready).
    [[nodiscard]] virtual std::uint64_t
    hook_sessions_begun(hook_key) const noexcept {
        return 0;
    }
    // A failed node's refusal and keeping, called by the connection and the closing nodes only (detail):
    template <typename, typename>
    friend class Database;
    template <typename>
    friend class End;
    template <typename>
    friend class EndSavePoint;

    /**
     * @brief This node failed and leaves its parent with work still queued on it: that work is never sent, and each of
     *        its statements gets its one outcome -- its error callback, with `why` -- rather than none (a coroutine
     *        that awaits one of them is resumed). Called before the node is popped (Huly QB-1283).
     */
    void fail_queued(error::db_error const &why, drained_query_observer *observer = nullptr);
    /// The same, its text made by `why()` only where a statement hears it: most often nothing is queued on the node, or
    /// only the statement whose failure failed it, told its own outcome before -- and the text is a string that repeats
    /// the server's message (Huly QB-1283).
    template <std::invocable Why>
    void
    fail_queued(Why const &why, drained_query_observer *observer = nullptr) {
        if (_queries.empty() && _sub_commands.size() == 1 && _sub_commands.front() && _sub_commands.front()->told_())
            drop_told_(observer);
        if (!_queries.empty() || !_sub_commands.empty()) [[unlikely]]
            fail_queued(why(), observer);
    }
    /// Whether this node is a statement's, failed and told, with nothing queued under it -- or one such node alone.
    [[nodiscard]] bool told_() const noexcept;
    /// The front node, of which that is true, leaves as fail_queued() has it leave.
    void drop_told_(drained_query_observer *observer);
    /// Tells `why` to every statement queued on this node now, and to those under it: what a drain does.
    void tell_queued_(error::db_error const &why, drained_query_observer *observer);

    /// Whether this node is a block or a savepoint that has failed -- a statement of it, a callback of it that threw:
    /// it sends nothing more, and what it queued is told "not sent" (Huly QB-1283). An End's or an EndSavePoint's false
    /// result means "roll back", never this.
    [[nodiscard]] virtual bool
    hook_failed_block(hook_key) const noexcept {
        return false;
    }

    /// A block's or a savepoint's closing node -- its End / EndSavePoint, queued after it in the same parent --, null
    /// for every other node (Huly QB-1283).
    [[nodiscard]] virtual Transaction *
    hook_closer(hook_key) const noexcept {
        return nullptr;
    }

    /**
     * @brief Keeps @p node alive until this closing node is destroyed (Huly QB-1283).
     *
     * A block or a savepoint that failed in its callback's own turn sends nothing it queued and leaves its parent at
     * once; its closing node keeps it until its ROLLBACK / ROLLBACK TO is answered, so a reference its callback handed
     * out stays valid as long as it did while its first queued statement was in flight. Every other node lets it go.
     */
    virtual void
    hook_keep(std::unique_ptr<Transaction> node, hook_key) noexcept {
        (void) node;
    }

    /// The node this closing node keeps (hook_keep()), null for every other node: a drain that fails this node tells what
    /// was queued on the kept one meanwhile with the same error, one rule for one event (Huly QB-1283).
    [[nodiscard]] virtual Transaction *
    hook_kept(hook_key) const noexcept {
        return nullptr;
    }

    /// A fluent node or a sync point also runs when drained, after the observer restores the owner's error (Huly QB-1284).
    virtual void
    hook_drained(hook_key) {}

    /// A closing node goes: what was queued meanwhile on the node it kept is told the block has ENDED, or its savepoint
    /// was rolled back -- never when the connection is being destroyed, whose callbacks never run
    /// -- each counted as a completed query.
    void tell_kept_(Transaction *kept, bool savepoint);
    /// On the ROOT, the Database overrides it: what counts the statements a failed node refuses (a completed query each).
    [[nodiscard]] virtual drained_query_observer *
    hook_refusal_observer(hook_key) noexcept {
        return nullptr;
    }
    /// On the ROOT, the Database overrides the three: the first cause of a failure that reached the root since its
    /// result was last made true -- kept (the first only), read (by an await() that finds a failure while error() holds
    /// no cause), forgotten where the root's result is made true and nowhere else: it lives exactly as long as the false
    /// result it explains (Huly QB-1283).
    virtual void
    hook_keep_found_cause(error::db_error const &why, hook_key) noexcept {
        (void) why;
    }
    [[nodiscard]] virtual error::db_error const *
    hook_found_cause(hook_key) const noexcept {
        return nullptr;
    }
    virtual void
    hook_forget_found_cause(hook_key) noexcept {}
    /// On the ROOT, the Database overrides it: where the nodes that hold callables of the application end, once the calls of
    /// the connection on the stack are over (Huly QB-1351).
    [[nodiscard]] virtual ended_callables *
    hook_ended(hook_key) noexcept {
        return nullptr;
    }
    void
    hook_end_() noexcept final {
        delete this;
    }
    /// Whether the end of this node, and of what is queued on it, releases nothing of the application's.
    [[nodiscard]] bool
    ends_quietly_() const noexcept {
        return _ends_quietly && _sub_commands.empty();
    }
    /// The same, from any node of the connection.
    [[nodiscard]] ended_callables *ended_() noexcept;
    /// `node` has left this one's queue, or was not taken into it: it ends here if it ends quietly, else once the calls of
    /// the connection on the stack are over -- a callable it holds may own the connection's last reference (Huly QB-1351).
    void let_go_(std::unique_ptr<Transaction> node) noexcept;
    /// The await() frames open on this node and on what it holds are told that they go.
    void leave_frames_() noexcept;
    /// A node on its way out: let go with the scope, an exception's included.
    struct leaving_node {
        Transaction                 &from;
        std::unique_ptr<Transaction> node;

        ~leaving_node() {
            from.let_go_(std::move(node));
        }
    };
    /// A call of the application's that queues on this node's connection: what ends under it ends with it.
    class queuing_call {
        std::optional<ended_callables::call> _call;

    public:
        explicit queuing_call(Transaction &of) noexcept {
            if (auto *const ended = of.ended_())
                _call.emplace(*ended);
        }
    };

    /// This node goes while an await() on it may pump: each of its frames is told (`node_completed`), with the node's
    /// failure if it failed and nothing was recorded, and taken out of the list.
    void end_frames_() noexcept;

    /// On the ROOT of a connection that is being destroyed: what it queued goes with it, and none of its callbacks
    /// runs -- a fluent node's included (Huly QB-1283). See discard_().
    bool _discarded{false};
    /// The error() this node holds was reported by an await() already: the next empty await() reports success.
    bool _reported{false};
    bool _kept_reported{false}; ///< on the ROOT: the reported mark of the word kept beside error() (keep_error_())
    bool _awaited{false};       ///< an await() linked a frame on this node once: its destruction tells the frames
    void
    discard_() noexcept {
        _discarded = true;
    }
    /// Whether the connection this node belongs to is being destroyed, or the call that queued it threw (push_threw_()): a
    /// fluent node, a sync point, then runs nothing.
    [[nodiscard]] bool
    discarded_() const noexcept {
        for (auto const *node = this; node != nullptr; node = node->_parent)
            if (node->_discarded)
                return true;
        return false;
    }

    // Statement timeout: applied on the server in the same simple-query batch as `BEGIN`
    // (`SET LOCAL statement_timeout`, transaction-scoped). Not socket idle time — see set_timeout().
    int _query_timeout_ms{0}; ///< Milliseconds for SET LOCAL on each BEGIN (0 = omit)

    Transaction() = delete;

    Transaction(const Transaction &) = delete;

    Transaction(Transaction &&) = delete;

    Transaction &operator=(const Transaction &) = delete;

    Transaction &operator=(Transaction &&) = delete;

    /**
     * @brief Constructs a nested transaction
     *
     * @param parent Pointer to the parent transaction
     * @param ends_quietly Whether the end of what it keeps releases nothing of the application's (`ends_quietly_v`)
     */
    explicit Transaction(Transaction *parent, bool ends_quietly = false);

    /**
     * @brief Constructs a root transaction
     *
     * @param storage Reference to prepared query storage
     */
    explicit Transaction(PreparedQueryStorage &storage);

public:
    /**
     * @brief Virtual destructor
     *
     * Cleans up any remaining queries and sub-transactions
     */
    virtual ~Transaction();

    /**
     * @brief Hook invoked when this command is popped from the parent's queue
     *
     * Used to finalize transaction/savepoint command pairs without relying on
     * destructor side effects (explicit lifecycle, coroutine-friendly).
     */
    virtual void on_before_pop();

    /**
     * @brief Sets the result status of the transaction
     *
     * @param value New result status (true for success, false for failure)
     */
    void result(bool value);

    /**
     * @brief Gets the current result status of the transaction
     *
     * @return bool Current result status
     */
    [[nodiscard]] bool result() const;

    /** Fail this command and expose its error to ancestors without skipping savepoint cleanup. */
    void fail(error::db_error const &err);

    using error_snapshot = std::vector<std::pair<Transaction *, error::db_error>>;

    /** Preserve prior errors before a savepoint body overwrites the connection error. */
    [[nodiscard]] error_snapshot snapshot_error_chain();

    /** Restore prior errors after a savepoint body has been rolled back and released: given up to it, they ask for no memory. */
    void restore_error_chain(error_snapshot prior) noexcept;

    /**
     * @brief Gets the parent transaction
     *
     * @return Transaction* Pointer to parent transaction or nullptr for root
     */
    [[nodiscard]] Transaction *parent() const;

    /**
     * @brief Whether the underlying connection can still accept new queries.
     *
     * The root `Database` overrides this to report its live connection state; a
     * sub-transaction delegates up to the root. Used by coroutine entry points and
     * the common callback queue to fail fast (a connection error) instead of
     * enqueuing work on a closed connection that could never complete.
     */
    [[nodiscard]] virtual bool
    is_connection_usable() const noexcept {
        const Transaction *p = parent();
        return p == nullptr || p->is_connection_usable();
    }

    /**
     * @brief Whether the underlying connection is currently inside a SQL transaction block.
     *
     * The root `Database` overrides this with its live `_txn_status`; a sub-transaction delegates
     * up. `with_transaction` uses it to fail FAST rather than send a second `BEGIN` on a
     * connection already in a transaction — PostgreSQL warns 25001 and flattens the nesting into
     * one session-level transaction, so the inner scope's COMMIT/ROLLBACK would silently end the
     * outer one and the other scope's writes would run outside any transaction (lost isolation).
     * Use SAVEPOINTs for nesting, not nested `with_transaction`.
     */
    [[nodiscard]] virtual bool
    in_transaction() const noexcept {
        const Transaction *p = parent();
        return p != nullptr && p->in_transaction();
    }

    /**
     * @brief Whether the connection's transaction block has FAILED (the last ReadyForQuery said `E`): PostgreSQL
     *        answers a COMMIT there with ROLLBACK, and every other statement with 25P02, until the block ends.
     *        `with_transaction` reads it to send ROLLBACK, not COMMIT, and fail (Huly QB-1283).
     */
    [[nodiscard]] bool
    in_failed_transaction() const noexcept {
        return hook_in_failed_transaction(hook_key{});
    }
    /// What the root answers it with: the Database overrides it.
    [[nodiscard]] virtual bool
    hook_in_failed_transaction(hook_key) const noexcept {
        const Transaction *p = parent();
        return p != nullptr && p->hook_in_failed_transaction(hook_key{});
    }

    /**
     * @brief Whether the last transaction block a statement ended had FAILED -- a COMMIT answered ROLLBACK, a COMMIT that
     *        failed --: each statement that ends a block sets it; a BEGIN and a session's end clear it (Huly QB-1283).
     */
    [[nodiscard]] bool
    last_transaction_failed() const noexcept {
        return hook_last_transaction_failed(hook_key{});
    }
    /// What the root answers it with: the Database overrides it.
    [[nodiscard]] virtual bool
    hook_last_transaction_failed(hook_key) const noexcept {
        const Transaction *p = parent();
        return p != nullptr && p->hook_last_transaction_failed(hook_key{});
    }

    /// At its turn -- `block_open`: the status of the last ReadyForQuery says a block is open --, a node that carries a
    /// turn check (`turn_check_()`: a unit's or a stream's BEGIN, a stream's DECLARE, FETCH or CLOSE) decides whether
    /// what it queued goes on the wire: dropped, never sent, its owner told (Huly QB-1283).
    virtual void
    hook_at_its_turn(bool /*block_open*/, hook_key) {}

    /// Whether this node decides at its turn (hook_at_its_turn()): a flag, read without a call on every statement's path.
    [[nodiscard]] bool
    turn_check_() const noexcept {
        return _turn_check;
    }

    /// The BEGIN this node sent was answered BEGIN. The root calls it on the node whose statement is in flight; the node
    /// of a unit that watches the block it opens overrides it: sent only on an idle status, it opened it (Huly QB-1283).
    virtual void
    hook_on_block_begin(hook_key) noexcept {}

    /// The root keeps `watch` as the record of the block its statements now run in; a node forwards it up.
    virtual void
    watch_block_(std::shared_ptr<block_watch> const &watch) noexcept {
        if (_parent != nullptr)
            _parent->watch_block_(watch);
    }
    /// A unit's BEGIN -- a with_transaction's, a query_stream's own -- is queued on the connection (+1), or answered or
    /// dropped (-1): the root counts them, so that a unit that begins meanwhile is refused before it sends anything
    /// (Huly QB-1283). A node forwards it up.
    virtual void
    hook_note_block_begin(int delta, hook_key) noexcept {
        if (_parent != nullptr)
            _parent->hook_note_block_begin(delta, hook_key{});
    }
    /// Whether a unit's BEGIN is queued on the connection and not answered yet (hook_note_block_begin()).
    [[nodiscard]] bool
    block_begin_queued() const noexcept {
        return hook_block_begin_queued(hook_key{});
    }
    /// What the root answers it with: the Database overrides it.
    [[nodiscard]] virtual bool
    hook_block_begin_queued(hook_key) const noexcept {
        const Transaction *p = parent();
        return p != nullptr && p->hook_block_begin_queued(hook_key{});
    }

protected:
    template <typename T, typename F>
    friend qb::io::async::task<::qb::pg::Reply<T>> with_transaction_impl(Transaction &tr, F &&f, transaction_mode mode);
    friend class unit_connection;
    /// The connection's liveness, read on the root, held by value by with_transaction, the only maker of the key: the
    /// connection's destruction finishes it; with no connection above, the empty holder (Huly QB-1283). Defined below.
    [[nodiscard]] virtual liveness liveness_(liveness_key key) const;
    /// A connection with nothing queued on it: a sync point on it is reached at once (Huly QB-1283). Defined below.
    [[nodiscard]] bool idle_connection_() const noexcept;

public:
    /// How many sessions of the connection have ended, read on the root: a unit acts on the session it began in only
    /// (Huly QB-1283).
    [[nodiscard]] std::uint64_t
    sessions_ended_now() const noexcept {
        const Transaction *t = this;
        while (t->parent() != nullptr)
            t = t->parent();
        return t->hook_sessions_ended(hook_key{});
    }

    /// How many transaction blocks the connection has seen end, read on the root: a stream sends nothing for a cursor
    /// whose block ended (Huly QB-1283).
    [[nodiscard]] std::uint64_t
    block_ends_now() const noexcept {
        const Transaction *t = this;
        while (t->parent() != nullptr)
            t = t->parent();
        return t->hook_block_ends(hook_key{});
    }

    /// Whether the block in progress on the connection has an owner -- a unit or a stream that opened it and ends it --,
    /// rather than plain SQL (Huly QB-1283).
    [[nodiscard]] bool
    block_owned() const noexcept {
        return hook_block_owned(hook_key{});
    }
    /// What the root answers it with: the Database overrides it.
    [[nodiscard]] virtual bool
    hook_block_owned(hook_key) const noexcept {
        const Transaction *p = parent();
        return p != nullptr && p->hook_block_owned(hook_key{});
    }

    /// The owner of `watch` is gone -- a unit's frame, or the last stream of the streams' block, destroyed: the root ends
    /// that block by the one rule of an abandoned block; true when its ROLLBACK is queued (Huly QB-1283). A node forwards
    /// it up.
    [[nodiscard]] virtual bool
    end_abandoned_block_(std::shared_ptr<block_watch> const &watch) noexcept {
        return _parent != nullptr && _parent->end_abandoned_block_(watch);
    }

    /**
     * @brief Whether the connection is calling back while it is not ready: a drain on the stack, or a hook or callback
     *        of it made while its state is not ready (a session that ended, or one not begun yet).
     * @details The root `Database` answers it; `await()` reads it on the connection, whatever node awaits: made
     *          there, `await()` leaves that node's error() and result as it found them -- the connection's word and the
     *          drain's failure; its status is still its own record (await_frame). A hook of a live session is not this
     *          (Huly QB-1283).
     */
    [[nodiscard]] bool
    calling_back() const noexcept {
        return hook_calling_back(hook_key{});
    }
    /// What the root answers it with: the Database overrides it.
    [[nodiscard]] virtual bool
    hook_calling_back(hook_key) const noexcept {
        return false;
    }

    /**
     * @brief Why an `await()` made now, that finds work queued, could never return, or null; the root `Database`
     *        answers it.
     * @details Under a completion callback of its own connection the queue does not advance -- nothing is sent, and the
     *          drain of an ended session waits for the callback's return --, and under a handler of its read dispatch
     *          nothing of the connection is read until the handler returns: an `await()` that finds work queued on its
     *          node is refused at once with this reason; one that finds none returns as before (Huly QB-1283).
     */
    [[nodiscard]] char const *
    refuses_await() const noexcept {
        return hook_refuses_await(hook_key{});
    }
    /// What the root answers it with: the Database overrides it.
    [[nodiscard]] virtual char const *
    hook_refuses_await(hook_key) const noexcept {
        return nullptr;
    }

    /// Adds a sub-transaction to the queue, and sends it if its turn is now. A throw leaves the session as it was before the
    /// call: `cmd` is not queued, and none of its callbacks is called (push_threw_()) (Huly QB-1283).
    void push_transaction(std::unique_ptr<Transaction> cmd);

    /// Removes and returns the next sub-transaction from the queue, or nullptr if empty.
    std::unique_ptr<Transaction> pop_transaction();

    /**
     * @brief Returns the next sub-transaction without removing it
     *
     * @return Transaction* Pointer to the next sub-transaction or nullptr if empty
     */
    [[nodiscard]] Transaction *next_transaction();

    /**
     * @brief Adds a query to the queue
     *
     * @param qry Pointer to the query
     */
    void push_query(std::unique_ptr<ISqlQuery> qry);

    /**
     * @brief Returns the next query without removing it
     *
     * @return ISqlQuery* Pointer to the next query or nullptr if empty
     */
    [[nodiscard]] ISqlQuery *next_query();

    /**
     * @brief Removes and returns the next query from the queue
     *
     * @return ISqlQuery* Pointer to the removed query or nullptr if empty
     */
    std::unique_ptr<ISqlQuery> pop_query();

    /**
     * @brief Fail and drain every still-queued query and sub-transaction.
     *
     * On a lost connection only the single in-flight query is failed by the
     * driver; queries queued behind it (pipelined calls, multi-statement
     * transaction blocks) and the queries of pending sub-transactions would
     * otherwise never have their error callback invoked — their callers'
     * `co_await` awaiters would suspend forever. This walks the whole subtree,
     * invoking each query's on_error so awaiters resume with the failure.
     *
     * Safe to call from on(disconnected): the coroutine completion path only
     * *schedules* a resume (it does not re-enter synchronously), and the queues
     * are swapped out before draining so a callback that enqueues new work does
     * not re-enter this traversal.
     *
     * @param err Error delivered to every drained query's on_error.
     * @param observer Told of each drained query before its on_error runs (the connection's
     *        statistics and its `on_query_complete` hook, Huly QB-115); null for none.
     */
    void fail_all_pending(error::db_error const &err, drained_query_observer *observer = nullptr);

    /**
     * @brief Handles the result status of a sub-command
     *
     * Called when a sub-command completes to update this transaction's status
     *
     * @param status Result status of the sub-command
     */
    virtual void on_sub_command_status(bool status);

    /**
     * @brief A sub-command failed with `why`: this node -- a block, a savepoint, the connection's root alike -- records
     *        `why` in the await() frames open on it, the first failure of its subtree (Huly QB-1283); then
     *        on_sub_command_status(false). A callback that threw is reported by its error, on the connection too.
     */
    void on_sub_command_failed(error::db_error const &why);

protected:
    /// This node's statement was answered, and its success callback threw `what`: that is its failure, kept on this node --
    /// what it queued is refused with it --, told to `tell`, then to its parent. Nothing asked for here can be refused: a
    /// coroutine that awaits the statement is told this, and nothing else (Huly QB-1284).
    template <typename Tell>
    void
    callback_failed_(char const *what, Tell &&tell) {
        _result                   = false;
        error::db_error const why = thrown_error(what);
        note_failure_(why);
        tell(copy_error(why));
        if (_parent)
            _parent->on_sub_command_failed(why);
    }

public:
    /**
     * @brief The query in flight of this node failed with `why`: its result goes false, and `why` is recorded in the
     *        await() frames of this node and of its parent -- the node it fails -- BEFORE any callback of the user runs:
     *        what that callback does next (a disconnect(), a refused push) never replaces the cause (Huly QB-1283).
     */
    void query_failed(error::db_error const &why);

    /**
     * @brief Called when a new command is started
     *
     * Notification that a new command is being processed
     */
    virtual void on_new_command();

    /**
     * @brief Called when a query returns a row description
     *
     * The unnamed argument carries the column descriptions.
     */
    virtual void on_new_row_description(row_description_type &&);

    /**
     * @brief Called when a query returns a data row
     *
     * The unnamed argument carries the row data.
     */
    virtual void on_new_data_row(row_data &&);

    /**
     * @brief Called when a CommandComplete message is received
     *
     * Stores the command tag in the current result set so that
     * rows_affected() can be queried by the application.
     *
     * @param tag CommandComplete tag (e.g. "INSERT 0 5", "SELECT 10")
     */
    virtual void on_command_complete(const std::string &tag);

    /// What a LISTEN or UNLISTEN issued through this API changed (Huly QB-111).
    enum class subscription_change : std::uint8_t {
        listen,      ///< `listen(channel)` succeeded
        unlisten,    ///< `unlisten(channel)` succeeded
        unlisten_all ///< `unlisten_all()` succeeded
    };

    /**
     * @brief A LISTEN / UNLISTEN issued through `listen()`, `unlisten()` or `unlisten_all()` succeeded
     *
     * Forwarded to the parent: the connection, at the root, keeps the set of channels it listens on and
     * replays it on every new session, before any user query (Huly QB-111). A LISTEN written as raw SQL
     * (`execute("LISTEN x")`) does not come through here and is not replayed.
     *
     * @param change What changed
     * @param channel The channel (empty for `unlisten_all`)
     */
    virtual void on_subscription_changed(subscription_change change, std::string_view channel);

    /**
     * @brief Begins a new transaction with success and error callbacks
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param on_success Callback called when transaction starts successfully
     * @param on_error Callback called if transaction start fails
     * @param mode Optional transaction mode settings
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &begin(CB_SUCCESS &&on_success, CB_ERROR &&on_error, transaction_mode mode = {});

    /**
     * @brief Begins a new transaction with only a success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param on_success Callback called when transaction starts successfully
     * @param mode Optional transaction mode settings
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &begin(CB_SUCCESS &&on_success, transaction_mode mode = {});

    /**
     * @brief Begins a transaction without callbacks (`co_await`; same SQL as callback `begin`).
     */
    [[nodiscard]] pg_reply_awaiter<resultset> begin();

    /**
     * @brief Begins a transaction with explicit mode (`co_await`).
     *
     * @param mode Transaction mode settings (isolation level, read-only, deferrable)
     * @return Awaiter resolving to the `BEGIN` result set
     */
    [[nodiscard]] pg_reply_awaiter<resultset> begin(transaction_mode mode);

    /**
     * @brief Creates a savepoint within the current transaction
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param name Name of the savepoint
     * @param on_success Callback called when savepoint is created successfully
     * @param on_error Callback called if savepoint creation fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &savepoint(std::string_view name, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief Creates a savepoint with only a success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param name Name of the savepoint
     * @param on_success Callback called when savepoint is created successfully
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &savepoint(std::string_view name, CB_SUCCESS &&on_success);

    /**
     * @brief Creates a savepoint without callbacks (`co_await`).
     */
    [[nodiscard]] pg_reply_awaiter<resultset> savepoint(std::string_view name);

    /**
     * @brief Rolls back to a named savepoint (`co_await`; `ROLLBACK TO SAVEPOINT`).
     *
     * @param name Name of the savepoint to roll back to
     * @return Awaiter resolving to the command result set
     */
    [[nodiscard]] pg_reply_awaiter<resultset> rollback_savepoint(std::string_view name);

    /**
     * @brief Releases a named savepoint (`co_await`; `RELEASE SAVEPOINT`).
     *
     * @param name Name of the savepoint to release
     * @return Awaiter resolving to the command result set
     */
    [[nodiscard]] pg_reply_awaiter<resultset> release_savepoint(std::string_view name);

    /**
     * @brief Executes a SQL query with success and error callbacks
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param expr SQL query to execute
     * @param on_success Callback called when query executes successfully
     * @param on_error Callback called if query execution fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &execute(std::string_view expr, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief Executes a SQL query with only a success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param expr SQL query to execute
     * @param on_success Callback called when query executes successfully
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &execute(std::string_view expr, CB_SUCCESS &&on_success);

    /**
     * @brief Executes SQL for coroutines only (`co_await` → Reply<resultset>).
     *
     * Synchronous blocking: use the callback overload with `qb::pg::discard_query` and
     * `qb::pg::discard_error`, then `Transaction::await()`.
     */
    [[nodiscard]] pg_reply_awaiter<resultset> execute(std::string_view expr);

    /**
     * @brief Simple-query protocol for coroutines (same as `execute(sql)`).
     *
     * Lets `with_transaction` bodies use `co_await tr.query("SELECT …")` on `Transaction&`.
     */
    [[nodiscard]] pg_reply_awaiter<resultset>
    query(std::string_view sql) {
        return execute(sql);
    }

    /**
     * @brief Inline parameterized query (coroutine): bind args and run in one call.
     *
     * @code
     *   auto r = co_await db.query("SELECT name FROM users WHERE id = $1", id);
     *   if (r) for (auto [name] : r.result().all<std::string>()) { ... }
     * @endcode
     *
     * Runs through the UNNAMED prepared statement (`""`), so it does not pollute the
     * prepared-statement cache and keeps full per-column binary result decoding.
     * Parameter OIDs are deduced from the C++ argument types (via `QueryParams`).
     * Parse+Describe and Bind+Execute are one queued command, so another query cannot
     * replace the unnamed statement between the two phases. This still costs two
     * server round-trips. For a hot, repeated query, prefer a named `prepare`.
     *
     * The arguments are read by the call itself, as every other form reads its own: the task may be kept, returned or
     * spawned, and nothing it was given has to outlive the call. A conversion that throws throws from the call. This
     * object has to live until the task starts: a spawned one starts at a later turn of the loop, and the object a callback
     * receives ends with its statement (call it on the connection there).
     *
     * Constrained to at least one bound argument so it never shadows `query(sql)`.
     */
    template <typename First, typename... Rest>
    [[nodiscard]] qb::io::async::task<qb::pg::Reply<resultset>>
    query(std::string sql, First &&first, Rest &&...rest) {
        return query_bound(std::move(sql), QueryParams(std::forward<First>(first), std::forward<Rest>(rest)...));
    }

private:
    /// The coroutine of query(sql, args...): it owns the text and the parameters already written (Huly QB-1284).
    [[nodiscard]] qb::io::async::task<qb::pg::Reply<resultset>> query_bound(std::string sql, QueryParams params);

    /**
     * @brief Queues both wire phases under a single command.
     */
    [[nodiscard]] pg_reply_awaiter<resultset> query_inline(std::string sql, QueryParams params);

public:
    /**
     * @brief Sends NOTIFY (publisher side; use a normal `database` connection).
     *
     * Builds safe `NOTIFY "channel" [, 'payload']` SQL. Empty @p payload omits the payload
     * clause (server default). Payload length is capped (see `notify_payload_max_bytes`).
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &notify(std::string_view channel, std::string_view payload, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief NOTIFY without payload (same as `notify(channel, "", cb, err)` but omits payload in
     * SQL).
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &notify(std::string_view channel, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /** @brief Coroutine NOTIFY (`co_await` → `Reply<void>`). Empty @p payload omits payload in
     * SQL. */
    [[nodiscard]] pg_reply_awaiter<void> notify(std::string_view channel, std::string_view payload = {});

    /**
     * @brief LISTEN on a channel (SQL `LISTEN "name"`).
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param channel Notification channel to subscribe to
     * @param on_success Callback called when the LISTEN succeeds
     * @param on_error Callback called if the LISTEN fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &listen(std::string_view channel, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /** @brief Coroutine LISTEN (`co_await` → `Reply<void>`; SQL `LISTEN "name"`). */
    [[nodiscard]] pg_reply_awaiter<void> listen(std::string_view channel);

    /**
     * @brief UNLISTEN on a channel (SQL `UNLISTEN "name"`).
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param channel Notification channel to unsubscribe from
     * @param on_success Callback called when the UNLISTEN succeeds
     * @param on_error Callback called if the UNLISTEN fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &unlisten(std::string_view channel, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief UNLISTEN on all channels (SQL `UNLISTEN *`).
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param on_success Callback called when the UNLISTEN succeeds
     * @param on_error Callback called if the UNLISTEN fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &unlisten_all(CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /** @brief Coroutine UNLISTEN (`co_await` → `Reply<void>`; SQL `UNLISTEN "name"`). */
    [[nodiscard]] pg_reply_awaiter<void> unlisten(std::string_view channel);
    /** @brief Coroutine UNLISTEN on all channels (`co_await` → `Reply<void>`; SQL `UNLISTEN *`). */
    [[nodiscard]] pg_reply_awaiter<void> unlisten_all();

    /**
     * @brief Prepares a SQL query with parameter types and callbacks
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param query_name Name for the prepared query
     * @param expr SQL query to prepare
     * @param types Sequence of parameter types
     * @param on_success Callback called when query is prepared successfully
     * @param on_error Callback called if query preparation fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &prepare(std::string_view query_name, std::string_view expr, type_oid_sequence &&types, CB_SUCCESS &&on_success,
                         CB_ERROR &&on_error);

    /**
     * @brief Prepares a SQL query with parameter types and success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param query_name Name for the prepared query
     * @param expr SQL query to prepare
     * @param types Sequence of parameter types
     * @param on_success Callback called when query is prepared successfully
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &prepare(std::string_view query_name, std::string_view expr, type_oid_sequence &&types, CB_SUCCESS &&on_success);

    /**
     * @brief Prepares for coroutines only (`co_await` → Reply<PreparedQuery>).
     *
     * Synchronous blocking: use `prepare(..., discard_prepare, discard_error)` then
     * `Transaction::await()`.
     */
    [[nodiscard]] pg_reply_awaiter<PreparedQuery> prepare(std::string_view query_name, std::string_view expr, type_oid_sequence types = {});

    /**
     * @brief Prepares a SQL query from a file with parameter types and callbacks
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param query_name Name for the prepared query
     * @param file_path Path to the file containing the SQL query
     * @param types Sequence of parameter types
     * @param on_success Callback called when query is prepared successfully
     * @param on_error Callback called if query preparation fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &prepare_file(std::string_view query_name, const std::filesystem::path &file_path, type_oid_sequence &&types,
                              CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief Prepares a SQL query from a file with parameter types and success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param query_name Name for the prepared query
     * @param file_path Path to the file containing the SQL query
     * @param types Sequence of parameter types
     * @param on_success Callback called when query is prepared successfully
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &prepare_file(std::string_view query_name, const std::filesystem::path &file_path, type_oid_sequence &&types,
                              CB_SUCCESS &&on_success);

    /**
     * @brief Prepare from file for coroutines only (`co_await` → Reply<PreparedQuery>).
     *
     * Synchronous blocking: `prepare_file(..., types, discard_prepare, discard_error)` then
     * `Transaction::await()`.
     */
    [[nodiscard]] pg_reply_awaiter<PreparedQuery> prepare_file(std::string_view query_name, const std::filesystem::path &file_path,
                                                               type_oid_sequence types = {});

    /**
     * @brief Executes a prepared query with parameters and callbacks
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param query_name Name of the prepared query to execute
     * @param params Parameters for the prepared query
     * @param on_success Callback called when query executes successfully
     * @param on_error Callback called if query execution fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &execute(std::string_view query_name, QueryParams &&params, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief Executes a prepared query with parameters and success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param query_name Name of the prepared query to execute
     * @param params Parameters for the prepared query
     * @param on_success Callback called when query executes successfully
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &execute(std::string_view query_name, QueryParams &&params, CB_SUCCESS &&on_success);

    /**
     * @brief Executes a prepared query with parameters and success callback (alternative
     * syntax)
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param query_name Name of the prepared query to execute
     * @param on_success Callback called when query executes successfully
     * @param params Parameters for the prepared query
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &execute(std::string_view query_name, CB_SUCCESS &&on_success, QueryParams &&params);

    /**
     * @brief Executes a prepared statement for coroutines only (`co_await`).
     *
     * Synchronous blocking: `execute(name, params, discard_query, discard_error)` then
     * `Transaction::await()`.
     */
    [[nodiscard]] pg_reply_awaiter<resultset> execute(std::string_view query_name, QueryParams &&params);

    /**
     * @brief Executes a SQL query from a file
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @tparam CB_ERROR Type of error callback function
     * @param file_path Path to the file containing the SQL query
     * @param on_success Callback called when query is executed successfully
     * @param on_error Callback called if query execution fails
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS, typename CB_ERROR>
    Transaction &execute_file(const std::filesystem::path &file_path, CB_SUCCESS &&on_success, CB_ERROR &&on_error);

    /**
     * @brief Executes a SQL query from a file with success callback
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param file_path Path to the file containing the SQL query
     * @param on_success Callback called when query is executed successfully
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &execute_file(const std::filesystem::path &file_path, CB_SUCCESS &&on_success);

    /**
     * @brief Execute SQL from file for coroutines only (`co_await` → Reply<resultset>).
     *
     * Synchronous blocking: `execute_file(path, discard_query, discard_error)` then
     * `Transaction::await()`.
     */
    [[nodiscard]] pg_reply_awaiter<resultset> execute_file(const std::filesystem::path &file_path);

    /**
     * @brief Set PostgreSQL **statement_timeout** for each later `BEGIN` on this connection.
     *
     * For a positive whole millisecond count, each later `begin()` (callback or `co_await`) sends
     * `SET LOCAL statement_timeout = N` in the **same** simple-query round-trip as `BEGIN`,
     * so the limit is **transaction-scoped** and cleared at `COMMIT`/`ROLLBACK`. Call **before**
     * `begin()`. The connection keeps the setting until changed. Use `qb::duration::zero()` to stop it.
     *
     * @param timeout Statement timeout as a `qb::duration` (zero or negative disables it)
     * @return Transaction& Reference to this transaction for chaining
     */
    Transaction &
    set_timeout(qb::duration timeout) {
        _query_timeout_ms =
            timeout > qb::duration::zero() ? static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count()) : 0;
        return *this;
    }

    /**
     * @brief Statement timeout applied by the next `SET LOCAL statement_timeout` with `begin()`
     *        (`qb::duration::zero()` = none).
     */
    [[nodiscard]] qb::duration
    get_timeout() const {
        return std::chrono::milliseconds(_query_timeout_ms);
    }

    /**
     * @brief Adds a callback to be executed after the next operation
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param on_success Callback to be executed after the next operation
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &then(CB_SUCCESS &&on_success);

    /**
     * @brief Adds a success callback to the transaction
     *
     * @tparam CB_SUCCESS Type of success callback function
     * @param on_success Callback to be executed on transaction success
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_SUCCESS>
    Transaction &success(CB_SUCCESS &&on_success);

    /**
     * @brief Adds an error callback to the transaction
     *
     * @tparam CB_ERROR Type of error callback function
     * @param on_error Callback to be executed on transaction error
     * @return Transaction& Reference to this transaction for chaining
     */
    template <typename CB_ERROR>
    Transaction &error(CB_ERROR &&on_error);

    /**
     * @brief Checks if the transaction has an error
     *
     * @return bool True if the transaction has an error, false otherwise
     */
    [[nodiscard]] bool has_error() const;

    /**
     * @brief Gets the error message of the transaction
     *
     * @return std::string& Reference to the error message
     */
    [[nodiscard]] const error::db_error &error() const;

    /**
     * @brief Gets the last results of the transaction
     *
     * @return result_impl& Reference to the last results
     */
    result_impl &results();

    /**
     * @brief Outcome snapshot returned by `await()`.
     *
     * Bundles the result set, the error, and the post-drain command status of a
     * fluent command batch into a copyable/movable value. Convertible to `bool`
     * (and callable via `operator()`) to test for overall success.
     */
    class status {
        friend class Transaction;

        result_impl     _results;
        error::db_error _error{no_error_yet};
        /// Reflects `Transaction::_result` after the work queue drained (set in `await()`).
        bool _command_ok{true};

    public:
        status() = default;

        ~status() = default;

        status(status &) = default;

        status(status &&) = default;

        status &operator=(status &) = default;

        status &operator=(status &&) = default;

        status(result_impl results, error::db_error error, bool command_ok)
            : _results(std::move(results))
            , _error(std::move(error))
            , _command_ok(command_ok) {}

        /**
         * True when the command batch completed without a failed sub-result and without a
         * PostgreSQL / client error on `_error` (SQLSTATE still `unknown_code` for success).
         */
        [[nodiscard]] explicit
        operator bool() const {
            return _command_ok && _error.sqlstate == sqlstate::unknown_code;
        }

        [[nodiscard]] bool
        operator()() const {
            return static_cast<bool>(*this);
        }

        [[nodiscard]] resultset
        results() {
            return {&_results};
        }

        [[nodiscard]] error::db_error &
        error() {
            return _error;
        }
    };

    /**
     * @brief Commits the current transaction without callbacks (`co_await`).
     */
    [[nodiscard]] pg_reply_awaiter<resultset> commit();

    /**
     * @brief Rolls back the current transaction without callbacks (`co_await`).
     */
    [[nodiscard]] pg_reply_awaiter<resultset> rollback();

    status await();

protected:
    /// On the ROOT, the Database overrides it: a failure written by the program's own call outside the loop's run -- a
    /// statement refused at its turn before anything of it left, as execute() queued it --, neither another call nor the
    /// loop run since, in the same event handler or tick callback: the await() chained on that call reports it, whatever
    /// that statement's callback queued (`execute(...).await()`); any other is told to its own caller only (Huly QB-1283).
    [[nodiscard]] virtual bool
    hook_failed_in_call(hook_key) const noexcept {
        return false;
    }
    /// On the ROOT, the Database overrides it: the dispatch a push made threw, `first` -- what it queued, or a block's
    /// opening node -- still queued. Whether the call may take it back: false once its statement has left, or was told: an
    /// error callback threw after it (Huly QB-1283).
    [[nodiscard]] virtual bool
    hook_take_back(Transaction *first, hook_key) noexcept {
        (void) first;
        return true;
    }
    /// On the ROOT, the Database overrides it: the dispatch a push made threw. Whether it left the session waiting for the
    /// answer of a statement never sent: the queue then goes on, now or once the read handler on the stack has returned.
    /// False where an error callback threw, the queue gone on (Huly QB-1283).
    [[nodiscard]] virtual bool
    hook_go_on(hook_key) noexcept {
        return false;
    }

private:
    /**
     * @brief Queues a block's two nodes as one, `opening` then `closing`, and dispatches once: the opening node names the
     *        closing one, and neither is ever queued without the other, nor a statement between them.
     * @details As push_transaction(), a throw leaves the session as it was before the call (push_threw_()) (Huly QB-1283).
     */
    void push_block_(std::unique_ptr<Transaction> opening, std::unique_ptr<Transaction> closing);
    /// What a push does with the exception it caught -- memory refused to the queue, to the statement's message or to the
    /// output buffer; an error callback's own --: `first`, and a block's closing node behind it, are taken back into their
    /// owners unless their statement has left or was told. Discarding a node runs no callback (Huly QB-1284).
    /// The session goes on. Whether the caller returns instead of
    /// rethrowing: its statement was told, and what could not be sent is another, which that callback had queued.
    [[nodiscard]] bool take_back_(Transaction *first, std::unique_ptr<Transaction> &opening, std::unique_ptr<Transaction> &closing) noexcept;
    /// The last step of a push that threw, called from its handler: take_back_(), then what it took back ends, the call over;
    /// rethrows where the caller is told.
    void push_threw_(Transaction *first, std::unique_ptr<Transaction> opening, std::unique_ptr<Transaction> closing);
    /// `node` refused, never queued: the connection is not usable, `err` says so here and up to the root, then to its callback.
    void refuse_push_(Transaction &node, error::connection_error const &err);
    /// The last step of a push on a connection that is not usable: its node, or a block's two, refused, then ended.
    void refuse_pushed_(std::unique_ptr<Transaction> opening, std::unique_ptr<Transaction> closing);
};

/// How a session ended with a block open that no unit and no stream owned -- one plain SQL opened (begin(), a fluent
/// Begin, `COMMIT; BEGIN` in a body) --: its end never left the client (lost: nothing of it was committed), or its COMMIT
/// or PREPARE TRANSACTION left and was never answered (its outcome unknown). open_in_doubt: whether one was open is not
/// known -- the string in flight opens it by one reading and not by another (string_ends_found()). Each tells less than
/// the one before it (Huly QB-1283).
enum class plain_end : std::uint8_t { none, lost, open_in_doubt, commit_in_doubt, prepare_in_doubt };

/**
 * @brief A connection's liveness, held by value by what may outlive the connection: alive() until the connection is
 *        destroyed, finished() from then on; and what the session the copy was taken in left of a plain block (Huly
 *        QB-1283).
 * @details A coroutine of this module -- with_transaction, query_stream, a notify consumer's receive() -- and an awaiter
 *          of the connection's own flows hold one, and read it after each resumption before they touch anything of the
 *          connection. Only the connection makes one (Database), and finishes it as it is destroyed; the empty holder --
 *          what Transaction::liveness_() answers on a node with no connection above it -- is never finished. A copy
 *          costs no atomic operation: the copies share a plain count, where a std::shared_ptr's count is a locked
 *          read-modify-write in every program that has started a thread. There is no move: no holder is ever left empty
 *          by one.
 *
 *          The copies share a record. A session that ends with a plain block open, or the end of one in flight, writes in
 *          the record its copies hold -- the count of sessions ended, and how the block ended (plain_end) -- and the
 *          connection takes a new record for the sessions after it (end_session_()): a record names one session, so a unit
 *          reads what ITS session left, whatever later sessions, its body or other coroutines did since, and reads it after
 *          the connection's destruction as well (lost_in_session()). A record nothing took is kept for the sessions after
 *          it: a new one is made only where a session ends so under a copy, and what a kept copy holds does not grow with
 *          the sessions lost after its own.
 *
 * THE THREAD RULE: a connection, its queue and every frame of its coroutines live on the thread of its loop. Every
 * holder is made, copied, read and destroyed on that thread, as the connection itself is, and none is handed to another
 * thread: nothing a program can name returns one (its two accessors take a liveness_key, which a program cannot make).
 */
class liveness {
    /// Shared by the copies taken in the sessions it names. The connection's first record outlives the others: it alone
    /// says whether the connection is finished, and each later one names it, so no record holds those between.
    struct record {
        unsigned      refs = 1;
        bool          finished{false}; ///< read on the first record
        plain_end     how{plain_end::none};
        std::uint64_t ended = 0;       ///< sessions ended, counted at the end of the session `how` names; 0: none
        record       *first = nullptr; ///< the connection's first record, held; null: this one
    };

public:
    liveness(liveness const &other) noexcept
        : _r(other._r) {
        if (_r != nullptr)
            ++_r->refs;
    }
    liveness &
    operator=(liveness const &other) noexcept {
        if (other._r != nullptr)
            ++other._r->refs;
        release(_r);
        _r = other._r;
        return *this;
    }
    ~liveness() {
        release(_r);
    }

    /// The connection lives (the empty holder: always).
    [[nodiscard]] bool
    alive() const noexcept {
        return !finished();
    }
    /// The connection was destroyed: nothing of it may be read.
    [[nodiscard]] bool
    finished() const noexcept {
        record const *r = _r;
        if (r == nullptr)
            return false;
        if (r->first != nullptr) [[unlikely]]
            r = r->first;
        return r->finished;
    }
    /// How the session `session` counts -- the sessions ended when it began -- ended a plain block, read from this copy:
    /// none if it did not, or if this copy was not taken in that session (Huly QB-1283).
    [[nodiscard]] plain_end
    lost_in_session(std::uint64_t session) const noexcept {
        return _r != nullptr && _r->ended == session + 1 ? _r->how : plain_end::none;
    }

private:
    friend class Transaction;
    template <typename, typename>
    friend class Database;

    liveness() noexcept = default; ///< the empty holder: no state, alive for ever
    explicit liveness(record *r) noexcept
        : _r(r) {}
    /// A connection's own: one record, alive until finish().
    [[nodiscard]] static liveness
    made() {
        return liveness{new record{}};
    }
    /// The connection is destroyed: every holder reads finished() from now on.
    void
    finish() noexcept {
        if (_r != nullptr)
            (_r->first != nullptr ? _r->first : _r)->finished = true;
    }
    /// The session that ends now -- `ended` sessions counted with it -- left a plain block `how`: written in the record
    /// its copies hold, and a new record takes over for the sessions after it. Cold: a session's end with a plain block.
    /// No record to take over (the allocation failed): this one goes on, written, and a later loss writes over it.
    void
    end_session_(std::uint64_t ended, plain_end how, bool last = false) noexcept {
        record *const old = _r;
        if (old->refs == 1)
            return; // no copy was taken of it: nobody to tell, and it serves the sessions after this one (Huly QB-1439)
        old->ended = ended;
        old->how   = how;
        if (last)
            return; // destruction has no successor session (Huly QB-1284)
        record *const next = new (std::nothrow) record{};
        if (next == nullptr) [[unlikely]]
            return;
        next->first = old->first != nullptr ? old->first : old;
        ++next->first->refs;
        _r = next;    // the connection's reference: the new record's first
        release(old); // and no longer the old one's
    }
    static void
    release(record *r) noexcept {
        while (r != nullptr && --r->refs == 0) {
            record *const first = r->first;
            delete r;
            r = first;
        }
    }

    record *_r = nullptr;
};

/// What only the module's own coroutines can make -- with_transaction (Transaction::liveness_()) and a notify consumer's
/// receive() (Database::connection_liveness_()) --: the accessors of a connection's liveness take one, so a class
/// derived from the connection, which could call them, cannot (Huly QB-1283).
class liveness_key {
    liveness_key() noexcept = default;

    template <typename>
    friend class notify_co_consumer;
    template <typename T, typename F>
    friend qb::io::async::task<::qb::pg::Reply<T>> with_transaction_impl(Transaction &tr, F &&f, transaction_mode mode);
    friend class unit_connection;
};

inline liveness
Transaction::liveness_(liveness_key key) const {
    const Transaction *p = parent();
    return p != nullptr ? p->liveness_(key) : liveness{};
}

/// Nothing queued on the connection: every statement queued before has had its ReadyForQuery -- a statement completes at
/// its ReadyForQuery, and its node goes in the same handler, before any coroutine it resumed runs --, so a sync point on it
/// would be reached at once. A node below the root never is one (a unit is given the connection itself).
inline bool
Transaction::idle_connection_() const noexcept {
    return _parent == nullptr && _sub_commands.empty() && _queries.empty();
}

} // namespace qb::pg::detail

namespace qb::pg {
/**
 * @brief Free-function form of `Transaction::await()`.
 *
 * Drains the transaction's pending work synchronously and returns its outcome
 * snapshot. Equivalent to `t.await()`.
 *
 * @param t Transaction to drain
 * @return detail::Transaction::status Outcome snapshot of the command batch
 */
inline detail::Transaction::status
await(detail::Transaction &t) {
    return t.await();
}
} // namespace qb::pg
