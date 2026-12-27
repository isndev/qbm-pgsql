/**
 * @file queries.h
 * @brief PostgreSQL query representation and management
 *
 * This file defines the data structures and classes for representing
 * and managing SQL queries for the PostgreSQL client, including:
 *
 * - Storage for prepared queries
 * - Parameter binding for prepared statements
 * - SQL query execution with callbacks
 * - Various query types (BEGIN, COMMIT, ROLLBACK, etc.)
 *
 * The implementation follows the PostgreSQL protocol for preparing
 * and executing queries, supporting both simple and prepared statements.
 *
 * @see qb::pg::detail::Transaction
 * @see qb::pg::detail::Database
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <cstdint>
#include <iomanip>
#include <iostream>
#include <list> // P2-1: LRU cache
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <qb/io.h>
#include <qb/system/container/unordered_map.h>
#include <qb/utility/branch_hints.h>
#include <qb/utility/owned_callable.h>

#include "./common.h"
#include "./error.h"
#include "./param_serializer.h"
#include "./protocol.h"
#include "./stats.h"
#include "./type_mapping.h"

namespace qb::pg::detail {
using namespace qb::pg;

/// The last parameter of every virtual function (`hook_...`) that ISqlQuery, Transaction and drained_query_observer gained
/// after 3.3.0. A class a program wrote on one of them for 3.3.0 cannot name it: no member of such a class overrides a hook,
/// whatever its name, and none is called in the library's place (Huly QB-1283).
struct hook_key {
    explicit hook_key() = default;
};

/**
 * @brief Structure for storing a prepared query definition
 *
 * Contains all the information needed to execute a prepared statement,
 * including its name, SQL expression, parameter types, and result description.
 */
struct PreparedQuery {
    std::string          name;            ///< Name of the prepared query
    std::string          expression;      ///< SQL expression
    std::vector<oid>     param_types;     ///< Types of parameters (was type_oid_sequence)
    row_description_type row_description; ///< Description of result columns
};

/**
 * @brief Storage for prepared queries with LRU eviction (P2-1)
 *
 * Provides a central repository for all prepared statements in the
 * database session, allowing them to be referenced by name.
 * Implements bounded capacity with LRU eviction to prevent unbounded growth.
 *
 * The cache mirrors the server: a named statement it evicts still exists in the backend
 * session until a `Close('S', name)` reaches it, so every eviction queues that name
 * (`has_pending_close()` / `take_pending_close()`), and the next Parse or Bind the client
 * sends carries the Close messages ahead of its own (Huly QB-207). A Parse makes room for
 * itself as it is written (`make_room_for()`), so the Close of the statement it pushes
 * out travels in the same message. The unnamed statement `""` is never closed: the next
 * unnamed Parse replaces it on the server. The message is made first, and the cache changed
 * last: one that cannot be made evicts nothing and loses no Close (Huly QB-1283).
 *
 * A statement whose cached plan the server reported stale -- SQLSTATE 0A000 from
 * `RevalidateCachedQuery`: a DDL changed its result columns -- is marked (`mark_stale()`), and
 * the connection re-prepares it before it binds it again (`refresh()` clears the mark, Huly
 * QB-114).
 */
class PreparedStorage {
    template <typename, typename>
    friend class ExecuteQuery;
    // Describing an execution at destruction borrows the key it holds (Huly QB-1284).
    [[nodiscard]] PreparedQuery const *
    find_key_(std::string const &key) const {
        const auto it = _prepared_queries.find(key);
        return it == _prepared_queries.cend() ? nullptr : &it->second.query;
    }

    // LRU cache implementation
    struct LruEntry {
        std::string                              name;         ///< Query name (key)
        PreparedQuery                            query;        ///< The prepared query
        mutable std::list<std::string>::iterator lru_iter;     ///< Iterator in LRU list (mutable for get())
        bool                                     stale{false}; ///< The server reported its cached plan stale
    };

    qb::unordered_map<std::string, LruEntry> _prepared_queries; ///< Map of queries
    mutable std::list<std::string>           _lru_list;         ///< LRU order list, reordered by get()
    size_t                                   _max_size{100};    ///< Max capacity
    size_t                                   _evicted_count{0}; ///< Stats: evicted
    size_t                                   _stale_count{0};   ///< Entries marked stale: one test per execution while 0
    std::vector<std::string>                 _pending_close;    ///< Evicted named statements the server still holds
    mutable std::uint64_t                    _hits{0};          ///< Stats: execute(name) found in the cache
    mutable std::uint64_t                    _misses{0};        ///< Stats: execute(name) refused, name not cached

public:
    /**
     * @brief Default constructor with default max size
     */
    PreparedStorage() = default;

    /**
     * @brief Construct with custom max size
     * @param max_size Maximum number of prepared queries to keep
     */
    explicit PreparedStorage(size_t max_size)
        : _max_size(max_size > 0 ? max_size : 100) {}

    PreparedStorage(const PreparedStorage &other);
    PreparedStorage &operator=(const PreparedStorage &other);
    /// Move construction and assignment carry the entries, their marks and the pending Closes, and leave
    /// the source as `clear()` leaves it: no entry, no pending Close, no mark counted.
    PreparedStorage(PreparedStorage &&other);
    PreparedStorage &operator=(PreparedStorage &&other) noexcept;

    /**
     * @brief Set the maximum cache size
     *
     * A smaller bound evicts the least recently used entries at once, down to the new bound;
     * the named ones are queued for a server-side Close. 0 restores the default (100).
     *
     * @param max_size New maximum size
     */
    void set_max_size(size_t max_size);

    /**
     * @brief Get current maximum cache size
     * @return size_t Max size
     */
    size_t
    max_size() const {
        return _max_size;
    }

    /**
     * @brief Get current number of cached queries
     * @return size_t Current size
     */
    size_t
    size() const {
        return _prepared_queries.size();
    }

    /**
     * @brief Get total number of evicted queries (stats)
     * @return size_t Eviction count
     */
    size_t
    evicted_count() const {
        return _evicted_count;
    }

    /**
     * @brief Named executions found in the cache (monotonic; the unnamed statement is not counted)
     */
    [[nodiscard]] std::uint64_t
    hits() const noexcept {
        return _hits;
    }

    /**
     * @brief Named executions refused because the name is not cached (monotonic): never
     *        prepared, evicted by the LRU, or dropped with the cache by `prepare_reconnect()`
     */
    [[nodiscard]] std::uint64_t
    misses() const noexcept {
        return _misses;
    }

    /**
     * @brief Checks if a prepared query exists
     *
     * @param name Name of the prepared query
     * @return bool True if the query exists, false otherwise
     */
    bool
    has(std::string_view name) const {
        return _prepared_queries.find(std::string(name)) != _prepared_queries.cend();
    }

    /**
     * @brief The cached statement named @p name, without promoting it (an observer's read)
     *
     * @param name Name of the prepared query
     * @return PreparedQuery const* The statement, or nullptr when it is not cached
     */
    [[nodiscard]] PreparedQuery const *
    find(std::string_view name) const {
        const auto it = _prepared_queries.find(std::string(name));
        return it == _prepared_queries.cend() ? nullptr : &it->second.query;
    }

    /**
     * @brief `has()` for an execution about to be sent, counted as a hit or a miss
     *
     * The unnamed statement `""` is the inline `query(sql, args...)` path's private slot, not a
     * cached statement, and is not counted.
     *
     * @param name Name of the prepared query
     * @return bool True if the query exists, false otherwise
     */
    bool
    lookup_for_execute(std::string_view name) const {
        const bool found = has(name);
        if (!name.empty())
            ++(found ? _hits : _misses);
        return found;
    }

    /**
     * @brief Make room for a statement about to be parsed
     *
     * When @p name is not cached and the cache is full, evicts the least recently used
     * entries until one slot is free, queuing each named one for a server-side Close. Called
     * while the Parse is being written, so that Close travels in the Parse's own message.
     *
     * @param name Name of the statement the Parse will create
     */
    void make_room_for(std::string_view name);

    /**
     * @brief Whether an evicted named statement still awaits its server-side Close
     */
    [[nodiscard]] bool
    has_pending_close() const noexcept {
        return !_pending_close.empty();
    }

    /// Their names, oldest eviction first: what the next message closes.
    [[nodiscard]] std::vector<std::string> const &
    pending_close() const noexcept {
        return _pending_close;
    }

    /// The named statement `make_room_for(name)` would evict, if any.
    [[nodiscard]] std::string const *evicts_for(std::string_view name) const;

    /**
     * @brief Take the names of the evicted statements the server still holds
     *
     * The caller writes one `Close('S', name)` per name ahead of the message it is sending.
     *
     * @return std::vector<std::string> The names, oldest eviction first; the queue is left empty
     */
    [[nodiscard]] std::vector<std::string>
    take_pending_close() noexcept {
        return std::exchange(_pending_close, {});
    }

    /**
     * @brief Adds a prepared query to storage
     *
     * Implements LRU eviction if over capacity.
     * Updates LRU order on access.
     *
     * @param query Prepared query to add
     * @return const PreparedQuery& Reference to the stored query
     */
    const PreparedQuery &push(PreparedQuery &&query);

    /**
     * @brief Retrieves a prepared query by name
     *
     * Updates LRU order on access (marks as recently used).
     *
     * @param name Name of the prepared query
     * @return PreparedQuery const& Reference to the prepared query
     * @throws std::out_of_range If the query doesn't exist
     */
    PreparedQuery const &get(std::string_view name) const;

    /**
     * @brief The server reported the cached plan of @p name stale (Huly QB-114)
     *
     * SQLSTATE 0A000 from `RevalidateCachedQuery`: a DDL changed the statement's result columns
     * since it was prepared, and every Bind of it fails until it is prepared again. No-op for a
     * name that is not cached.
     *
     * @param name Name of the prepared query
     */
    void mark_stale(std::string_view name);

    /**
     * @brief Whether any cached statement is marked stale: the one test an execution pays
     */
    [[nodiscard]] bool
    has_stale() const noexcept {
        return _stale_count != 0;
    }

    /**
     * @brief Whether @p name is cached and marked stale
     *
     * @param name Name of the prepared query
     * @return bool True when its next execution must re-prepare it first
     */
    [[nodiscard]] bool is_stale(std::string_view name) const;

    /**
     * @brief The statement @p name was prepared again: its new result columns, its mark cleared
     *
     * No-op for a name that is no longer cached.
     *
     * @param name Name of the prepared query
     * @param description The RowDescription the re-preparation's Describe returned (empty: no rows)
     */
    void refresh(std::string_view name, row_description_type &&description);

    /**
     * @brief Clear all prepared queries
     *
     * For a new backend session: the statements of the old one, and the Closes still owed to
     * it, died with it.
     */
    void
    clear() {
        _prepared_queries.clear();
        _lru_list.clear();
        _pending_close.clear();
        _stale_count = 0;
    }

private:
    /**
     * @brief Evict least recently used entries until at most @p limit remain: all of them, or none if it throws
     */
    void evict_down_to(size_t limit);

    /**
     * @brief Evict the least recently used entry, queuing its server-side Close when named: its room is reserved
     */
    void evict_lru() noexcept;

    void swap(PreparedStorage &other);
};

// Maintain backward compatibility
using PreparedQueryStorage = PreparedStorage;

/**
 * @brief Prefix @p tail with one `Close('S', name)` per statement @p storage evicted and the
 *        server still holds, emptying that queue (Huly QB-207)
 *
 * @p tail is a Parse or a Bind sequence ending with its own Sync, so a Close travels inside
 * the extended-query cycle that Sync closes. Out of line: the queue is empty on every message
 * but the one that follows an eviction.
 *
 * @param storage The session's statement cache; its pending-close queue is drained, last: what throws leaves it as it was
 * @param tail The message the Closes precede
 * @param parsed The name of the statement @p tail is the Parse of, if it is one: room is made for it, and what that evicts
 *        is closed too, after the others
 * @return message The Closes, then @p tail
 */
[[nodiscard]] message close_evicted_statements_before(PreparedStorage &storage, message &&tail, std::string const *parsed = nullptr);

/**
 * @brief Parse + Describe('S') + Sync of @p query: the message a preparation sends
 *
 * @param query The statement to prepare
 * @return message The three messages, packed
 */
[[nodiscard]] message parse_describe_sync(PreparedQuery const &query);

/**
 * @brief Close('S') + Parse + Describe('S') + Sync of @p query, preceded by the Closes the
 *        cache still owes: the re-preparation of a statement whose cached plan went stale
 *        (Huly QB-114)
 *
 * The Close comes first because the backend still holds the name -- a Parse of a name it
 * holds fails with 42P05 -- and the cycle ends with its own Sync, so the ReadyForQuery that
 * answers it says when the statement is ready to be bound again.
 *
 * @param storage The session's statement cache; its pending-close queue is drained
 * @param query The statement to prepare again
 * @return message The message to send
 */
[[nodiscard]] message reprepare_statement(PreparedStorage &storage, PreparedQuery const &query);

/**
 * @brief Class for managing query parameters
 *
 * Encapsulates parameters for prepared statements, handling
 * type conversion and binary encoding according to PostgreSQL protocol.
 */
class QueryParams {
    std::vector<byte>    _params;      ///< Serialized parameters
    std::vector<integer> _param_types; ///< OIDs for parameter types

public:
    /**
     * @brief Constructs an empty parameter set
     */
    QueryParams() = default;

    /**
     * @brief Constructs parameter set from variadic arguments
     *
     * Uses template argument deduction to convert various parameter types
     * to their PostgreSQL binary representation.
     *
     * The single-argument case is constrained to exclude QueryParams itself so
     * this forwarding constructor does not hijack the copy/move constructors
     * (a `QueryParams b(a)` from a non-const lvalue would otherwise bind here and
     * try to *serialize* `a` instead of copying it).
     *
     * @tparam T Parameter types
     * @param args Parameter values
     */
    template <typename... T,
              std::enable_if_t<!(sizeof...(T) == 1 && std::conjunction_v<std::is_same<std::decay_t<T>, QueryParams>...>), int> = 0>
    QueryParams(T &&...args) {
        if constexpr (sizeof...(T) > 0) {
            ParamSerializer serializer;
            serializer.serialize_params(std::forward<T>(args)...);
            _params      = std::move(serializer).params_buffer(); // each takes its own part, and leaves the other
            _param_types = std::move(serializer).param_types();
        }
    }

    /**
     * @brief Gets the serialized parameters
     *
     * @return std::vector<byte>& Reference to the serialized parameters
     */
    std::vector<byte> &
    get() {
        return _params;
    }

    /**
     * @brief Gets the serialized parameters (const version)
     *
     * @return const std::vector<byte>& Const reference to the serialized parameters
     */
    const std::vector<byte> &
    get() const {
        return _params;
    }

    /**
     * @brief Gets the parameter types
     *
     * @return const std::vector<integer>& Const reference to parameter OIDs
     */
    const std::vector<integer> &
    param_types() const {
        return _param_types;
    }

    /**
     * @brief Gets the number of parameters
     *
     * @return smallint The number of parameters
     */
    smallint param_count() const;

    /**
     * @brief Checks if the parameter set is empty
     *
     * @return bool True if there are no parameters, false otherwise
     */
    bool
    empty() const {
        return _params.empty();
    }
};

/**
 * @brief Interface for SQL queries
 *
 * Base class for all SQL query implementations, providing a common
 * interface for getting the query message and handling callbacks.
 */
class ISqlQuery {
public:
    ISqlQuery() = default;

    virtual ~ISqlQuery() = default;

    /**
     * @brief Checks if the query is valid
     *
     * @return bool True if the query is valid, false otherwise
     */
    virtual bool
    is_valid() const {
        return true;
    }

    /**
     * @brief Gets the PostgreSQL protocol message for the query
     *
     * @return message Message to send to the server
     * @throw error::client_error when no message can say the query -- a null byte in one of its texts, more bytes than a
     *        length field counts --: the query fails with it, and nothing is sent (Huly QB-1284)
     */
    virtual message get() const = 0;

    /**
     * @brief Called when the query succeeds
     */
    virtual void on_success() const = 0;

    /**
     * @brief Called when the query fails
     *
     * @param err Error information
     */
    virtual void on_error(error::db_error const &err) const = 0;

    /**
     * @brief What this query is, for `database::on_query_complete` (Huly QB-115)
     *
     * Fills `kind`, and `name` / `sql` when the query has them; the views live as long as
     * the query. The connection fills `duration`, `ok` and `error`.
     *
     * @return query_info The query's description
     */
    [[nodiscard]] virtual query_info describe() const = 0;

    /**
     * @brief The named prepared statement this query binds; empty for any other query, and for
     *        the unnamed statement of an inline `query(sql, args...)`
     *
     * What the connection reads to re-prepare a statement whose cached plan went stale (Huly
     * QB-114), without the cache lookup `describe()` makes.
     *
     * @return std::string_view The statement's name, valid as long as the query
     */
    [[nodiscard]] virtual std::string_view
    hook_prepared_statement(hook_key) const noexcept {
        return {};
    }
};

/**
 * @brief A `query_info` with only its `kind`, `name` and `sql` set
 */
[[nodiscard]] inline query_info
describe_query(query_kind kind, std::string_view name = {}, std::string_view sql = {}) noexcept {
    query_info info;
    info.kind = kind;
    info.name = name;
    info.sql  = sql;
    return info;
}

/**
 * @brief Base implementation of SQL query with callbacks
 *
 * Provides a base implementation for SQL queries with success and error callbacks.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class SqlQuery : public ISqlQuery {
    static_assert(qb::detail::owns_callable<CB_SUCCESS>::value);
    qb::detail::owned_callable_t<CB_SUCCESS> _on_success; ///< Success callback
    static_assert(qb::detail::owns_callable<CB_ERROR, error::db_error const &>::value);
    qb::detail::owned_callable_t<CB_ERROR> _on_error; ///< Error callback

public:
    /**
     * @brief Constructs a SQL query with callbacks
     *
     * @param success Success callback
     * @param error Error callback
     */
    SqlQuery(CB_SUCCESS &&success, CB_ERROR &&error)
        : _on_success(qb::detail::to_own<CB_SUCCESS>(success))
        , _on_error(qb::detail::to_own<CB_ERROR>(error)) {}

    virtual ~SqlQuery() = default;

    /**
     * @brief Calls the success callback
     */
    void
    on_success() const final {
        _on_success();
    }

    /**
     * @brief Calls the error callback
     *
     * @param err Error information
     */
    void
    on_error(error::db_error const &err) const final {
        _on_error(err);
    }
};

/**
 * @brief Query for beginning a transaction
 *
 * Creates a BEGIN statement with optional transaction mode (isolation level, etc.).
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class BeginQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    transaction_mode _mode;                   ///< Transaction mode
    int              _statement_timeout_ms{}; ///< If &gt; 0, append SET LOCAL statement_timeout (ms)

public:
    /**
     * @brief Constructs a BEGIN query
     *
     * @param mode Transaction mode
     * @param statement_timeout If positive, same round-trip runs
     *        `SET LOCAL statement_timeout = N` (milliseconds) after BEGIN
     * @param success Success callback
     * @param error Error callback
     */
    BeginQuery(transaction_mode mode, qb::duration statement_timeout, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _mode(mode)
        , _statement_timeout_ms(statement_timeout > qb::duration::zero()
                                    ? static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(statement_timeout).count())
                                    : 0) {}

    /**
     * @brief Creates the BEGIN message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        std::string sql = "BEGIN ";
        sql += to_string(_mode);
        if (_statement_timeout_ms > 0) {
            sql += "; SET LOCAL statement_timeout = ";
            sql += std::to_string(_statement_timeout_ms);
        }
        QB_LOG_DEBUG("[pgsql] Send BEGIN: \"" << sql << "\"");
        message m(query_tag);
        m.write(sql);
        return m;
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::begin);
    }
};

/**
 * @brief Query for committing a transaction
 *
 * Creates a COMMIT statement to finalize a transaction.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class CommitQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
public:
    /**
     * @brief Constructs a COMMIT query
     *
     * @param success Success callback
     * @param error Error callback
     */
    CommitQuery(CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error)) {}

    /**
     * @brief Creates the COMMIT message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send COMMIT");
        message m(query_tag);
        m.write("commit");
        return m;
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::commit);
    }
};

/**
 * @brief Query for rolling back a transaction
 *
 * Creates a ROLLBACK statement to abort a transaction.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class RollbackQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
public:
    /**
     * @brief Constructs a ROLLBACK query
     *
     * @param success Success callback
     * @param error Error callback
     */
    RollbackQuery(CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error)) {}

    /**
     * @brief Creates the ROLLBACK message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send ROLLBACK");
        message m(query_tag);
        m.write("rollback");
        return m;
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::rollback);
    }
};

/**
 * @brief Quote a value as a PostgreSQL SQL identifier: wrap in double quotes and double any
 *        embedded double quote (per SQL identifier syntax, matching libpq's PQescapeIdentifier).
 *
 * SECURITY: savepoint names are the ONE user-supplied value the module injects into a
 * simple-query string (`savepoint <name>`) rather than binding out-of-band. Without quoting, a
 * name like `s; DROP TABLE users; --` executes a second statement. Quoting turns any name into a
 * single literal identifier, so injection is impossible regardless of which API (callback or
 * co_await) supplied it. The co_await path additionally rejects non-alnum names early; this is
 * the belt-and-suspenders that also covers the callback path.
 */
[[nodiscard]] inline std::string
pg_quote_identifier(std::string const &ident) {
    std::string out;
    out.reserve(ident.size() + 2);
    out.push_back('"');
    for (char const c : ident) {
        if (c == '"')
            out.push_back('"'); // double an embedded quote
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

/// The simple query made of @p verb and a savepoint's name.
/// @throw error::client_error for a name that holds a null byte, which no text of a message can (Huly QB-1284)
[[nodiscard]] message savepoint_message(std::string verb, std::string const &name);

/**
 * @brief Query for creating a savepoint
 *
 * Creates a SAVEPOINT statement within a transaction.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class SavePointQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    std::string _name; ///< Savepoint name (owned copy — never a dangling reference)

public:
    /**
     * @brief Constructs a SAVEPOINT query
     *
     * @param name Savepoint name
     * @param success Success callback
     * @param error Error callback
     */
    SavePointQuery(std::string const &name, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _name(name) {}

    /**
     * @brief Creates the SAVEPOINT message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send SAVEPOINT " << _name);
        return savepoint_message("savepoint ", _name);
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::savepoint, _name);
    }
};

/**
 * @brief Query for releasing a savepoint
 *
 * Creates a RELEASE SAVEPOINT statement within a transaction.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class ReleaseSavePointQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    std::string _name; ///< Savepoint name (owned copy — never a dangling reference)

public:
    /**
     * @brief Constructs a RELEASE SAVEPOINT query
     *
     * @param name Savepoint name
     * @param success Success callback
     * @param error Error callback
     */
    ReleaseSavePointQuery(std::string const &name, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _name(name) {}

    /**
     * @brief Creates the RELEASE SAVEPOINT message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send RELEASE SAVEPOINT " << _name);
        return savepoint_message("release savepoint ", _name);
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::release_savepoint, _name);
    }
};

/**
 * @brief Query for rolling back to a savepoint
 *
 * Creates a ROLLBACK TO SAVEPOINT statement within a transaction.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class RollbackSavePointQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    std::string _name; ///< Savepoint name (owned copy — never a dangling reference)

public:
    /**
     * @brief Constructs a ROLLBACK TO SAVEPOINT query
     *
     * @param name Savepoint name
     * @param success Success callback
     * @param error Error callback
     */
    RollbackSavePointQuery(std::string const &name, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _name(name) {}

    /**
     * @brief Creates the ROLLBACK TO SAVEPOINT message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send ROLLBACK TO SAVEPOINT " << _name);
        return savepoint_message("rollback to savepoint ", _name);
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::rollback_savepoint, _name);
    }
};

/**
 * @brief Query for executing a simple SQL statement
 *
 * Creates a query for direct execution of SQL expressions.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class SimpleQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    const std::string _expression; ///< SQL expression

public:
    /**
     * @brief Constructs a simple query
     *
     * @param expr SQL expression
     * @param success Success callback
     * @param error Error callback
     */
    SimpleQuery(std::string &&expr, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _expression(std::move(expr)) {}

    /**
     * @brief Creates the query message
     *
     * @return message Message to send to the server
     */
    message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send QUERY \"" << _expression << "\"");
        message m(query_tag);
        m.write(_expression, "the query");

        return m;
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::simple, {}, _expression);
    }
};

/**
 * @brief Query for preparing a statement
 *
 * Creates a query for preparing a named statement according to the PostgreSQL protocol.
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class ParseQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    PreparedStorage     &_storage; ///< The session's statement cache: room is made in it as the Parse is written
    PreparedQuery const &_query;   ///< Prepared query definition

public:
    ParseQuery(PreparedStorage &storage, PreparedQuery const &query, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _storage(storage)
        , _query(query) {}

    bool
    is_valid() const final {
        // The Parse message encodes the parameter-type count as an int16, but get()
        // writes every OID entry. More than 32767 declared types would truncate the
        // count while still emitting all entries, desynchronizing the wire stream.
        // Reject here (like ExecuteQuery's missing-statement check) so the failure goes
        // through the normal on_error path instead of corrupting the connection. This is
        // the Parse-side twin of the Bind guard ParamSerializer::ensure_param_count_fits().
        if (qb::likely(_query.param_types.size() <= static_cast<std::size_t>(std::numeric_limits<smallint>::max())))
            return true;
        QB_LOG_CRIT("[pgsql] PARSE rejected: " << _query.param_types.size() << " parameter types exceed protocol max 32767");
        return false;
    }

    /**
     * @brief Parse + Describe + Sync, preceded by the Close of every statement the cache
     *        evicted — including the one this Parse pushes out of a full cache (Huly QB-207)
     *
     * Called once, when the query is sent: the eviction happens here, not when ParseComplete
     * arrives, so its `Close('S', name)` rides in this message instead of costing a round
     * trip. The server answers each Close with CloseComplete ahead of ParseComplete; closing a
     * name the backend does not know is not an error.
     */
    [[nodiscard]] message
    get() const final {
        QB_LOG_DEBUG("[pgsql] Send PARSE QUERY \"" << _query.expression << "\"");
        if (_storage.size() < _storage.max_size() && !_storage.has_pending_close())
            return parse_describe_sync(_query);
        return close_evicted_statements_before(_storage, parse_describe_sync(_query), &_query.name);
    }

    [[nodiscard]] query_info
    describe() const final {
        return describe_query(query_kind::prepare, _query.name, _query.expression);
    }
};

/**
 * @brief Prepared statement execution
 *
 * @tparam CB_SUCCESS Type of success callback
 * @tparam CB_ERROR Type of error callback
 */
template <typename CB_SUCCESS, typename CB_ERROR>
class ExecuteQuery final : public SqlQuery<CB_SUCCESS, CB_ERROR> {
    PreparedStorage &_storage;    ///< Prepared statement storage (hit/miss counted, owed Closes drained)
    std::string      _query_name; ///< Query name to execute
    QueryParams      _params;     ///< Query parameters

public:
    /**
     * @brief Constructs an execute query
     *
     * @param storage Prepared statement storage
     * @param query_name Query name to execute
     * @param params Query parameters
     * @param success Success callback
     * @param error Error callback
     */
    ExecuteQuery(PreparedStorage &storage, std::string_view query_name, QueryParams &&params, CB_SUCCESS &&success, CB_ERROR &&error)
        : SqlQuery<CB_SUCCESS, CB_ERROR>(std::forward<CB_SUCCESS>(success), std::forward<CB_ERROR>(error))
        , _storage(storage)
        , _query_name(query_name)
        , _params(std::move(params)) {}

    bool
    is_valid() const final {
        if (qb::likely(_storage.lookup_for_execute(_query_name)))
            return true;
        QB_LOG_CRIT("[pgsql] Error prepared query " << _query_name << " not registered");
        return false;
    }

    /**
     * @brief Bind + Execute + Sync — preceded, in the rare message that follows a cache shrink
     *        (`set_max_size()`), by the Close of each statement it evicted (Huly QB-207)
     */
    message
    get() const final {
        if (_storage.has_pending_close()) [[unlikely]]
            return close_evicted_statements_before(_storage, bind_execute_sync());
        return bind_execute_sync();
    }

    /// The statement's SQL when it is still cached (an observer's read: no LRU promotion).
    [[nodiscard]] query_info
    describe() const final {
        PreparedQuery const *const query = _storage.find_key_(_query_name);
        return describe_query(query_kind::execute, _query_name, query ? std::string_view{query->expression} : std::string_view{});
    }

    [[nodiscard]] std::string_view
    hook_prepared_statement(hook_key) const noexcept final {
        return _query_name;
    }

private:
    [[nodiscard]] message
    bind_execute_sync() const {
        const auto &query = _storage.get(_query_name);
        // The three messages are one buffer, asked for once: the texts' null bytes, the counts and the parameters' format; the
        // parameters; a format a column; Execute (10) and Sync (5).
        constexpr std::size_t fixed = 1 + 1 + 3 * sizeof(smallint) + sizeof(smallint) + 10 + 5;
        message               cmd(bind_tag, fixed + query.name.size() + _params.get().size() + query.row_description.size() * sizeof(smallint));

        // Exact format expected by PostgreSQL for a Bind message:
        // 1. Portal name (empty = unnamed)
        cmd.write("");

        // 2. Prepared statement name
        cmd.write(query.name, "the statement's name");

        // 3. Parameter format codes (PostgreSQL Bind message)
        // 0 = no parameters or all default (text); 1 = single code applies to every
        // parameter. We send binary (1) for all parameters when there are any.
        const smallint param_count = _params.param_count();
        if (param_count == 0) {
            cmd.write(static_cast<smallint>(0));
        } else {
            cmd.write(static_cast<smallint>(1));
            cmd.write(static_cast<smallint>(1)); // binary
        }

        // 4. Total number of parameters
        cmd.write(param_count);

        // 5. Parameter values
        if (!_params.empty() && param_count > 0) {
            // Skip the count in the parameters buffer
            const std::vector<byte> &param_buffer = _params.get();
            if (param_buffer.size() > sizeof(smallint)) {
                const byte *data      = param_buffer.data() + sizeof(smallint);
                size_t      data_size = param_buffer.size() - sizeof(smallint);

                if (data_size == 0) {
                    QB_LOG_WARN("[pgsql] Bind: param_count=" << param_count << " but serialized payload is empty");
                }
                // Copy the raw data
                cmd.write_sv({reinterpret_cast<char const *>(data), data_size}, "the parameters");
            } else {
                QB_LOG_WARN("[pgsql] Bind: param_count=" << param_count << " but parameter buffer missing payload");
            }
        }

        // 6. Result-column format codes (one per column, or 0 = default all text).
        // Binary for scalars; text for string-like OIDs so DataRow matches decoders.
        const auto    &rd   = query.row_description;
        const smallint ncol = static_cast<smallint>(rd.size());
        cmd.write(ncol);
        for (auto const &fd : rd) {
            const smallint fmt = type_oid_prefers_binary_result_format(fd.type_oid) ? 1 : 0;
            cmd.write(fmt);
        }

        // 7. Execute message (empty portal, no row limit)
        message execute(execute_tag, 1 + sizeof(integer));
        execute.write("");
        execute.write(0);
        cmd.pack(execute);

        // 8. Sync message
        cmd.pack(message(sync_tag));
        return cmd;
    }
};

} // namespace qb::pg::detail
