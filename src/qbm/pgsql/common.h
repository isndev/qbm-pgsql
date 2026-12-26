/**
 * @file common.h
 * @brief Common types and utilities for PostgreSQL client
 *
 * This file contains the core type definitions and utility classes
 * used throughout the PostgreSQL client library. It includes:
 *
 * - Connection option structures
 * - Field description structures
 * - Binary data handling (bytea)
 * - Transaction isolation levels
 * - Input buffer management
 *
 * The file also documents the type mapping between PostgreSQL and C++
 * data types, serving as a reference for data conversions.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#ifndef QBM_PGSQL_NOT_QB_COMMON_H
#define QBM_PGSQL_NOT_QB_COMMON_H

#include <chrono>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <qb/system/container/unordered_map.h>
#include <qb/system/parse.h>
#include <qb/system/time.h>
#include <qb/uuid.h>

#include "./pg_types.h"
#include "./util/streambuf.h"

namespace qb {
namespace pg {

/**
 * @brief Buffer type for field data from PostgreSQL query results
 *
 * An input iterator buffer that provides efficient streaming access to field data
 * returned from PostgreSQL queries. This allows processing large data fields
 * without loading the entire content into memory at once.
 */
using field_buffer = qb::util::input_iterator_buffer;

/**
 * @brief Short unique string to refer to a database.
 *
 * A lightweight identifier for database connections that can be used instead of
 * connection strings. Database aliases provide a convenient way to refer to
 * database connections without repeating the full connection parameters.
 *
 * @see @ref connstring
 * @see qb::pg::db_service
 */
struct dbalias : std::string {
    /** @brief Base string type */
    using base_type = std::string;

    /**
     * @brief Default constructor
     *
     * Creates an empty database alias.
     */
    dbalias()
        : base_type() {}

    /**
     * @brief Constructor from string
     *
     * Creates a database alias from an existing string.
     *
     * @param rhs The string to use as a database alias
     */
    explicit dbalias(std::string const &rhs)
        : base_type(rhs) {}

    /**
     * @brief Swap contents with another database alias
     *
     * Efficiently exchanges the contents of this alias with another.
     *
     * @param rhs The database alias to swap with
     */
    void
    swap(dbalias &rhs) /* no_throw */
    {
        base_type::swap(rhs);
    }

    /**
     * @brief Swap contents with a string
     *
     * Efficiently exchanges the contents of this alias with a string.
     *
     * @param rhs The string to swap with
     */
    void
    swap(std::string &rhs) /* no_throw */
    {
        base_type::swap(rhs);
    }

    /**
     * @brief Assignment operator from string
     *
     * Assigns a new value to this database alias from a string.
     *
     * @param rhs The string to assign from
     * @return Reference to this database alias after assignment
     */
    dbalias &
    operator=(std::string const &rhs) {
        dbalias tmp(rhs);
        swap(tmp);
        return *this;
    }
};

/**
 * @brief TLS certificate verification level for `ssl://` (secure) connections.
 *
 * The secure database always encrypts (it sends the PostgreSQL SSLRequest and
 * requires TLS); this selects how strictly the server certificate is checked,
 * mirroring the strict end of libpq's `sslmode`:
 *   - `none` ≈ libpq `require` — encrypt, do NOT verify the certificate;
 *   - `full` ≈ libpq `verify-full` — verify the chain against the system trust
 *     store AND that the certificate matches the connection host.
 *
 * libpq's intermediate `verify-ca` (verify the chain but NOT the host) is
 * intentionally omitted: a valid certificate issued for a *different* host still
 * passes it, leaving an active-MITM window — use `full`. libpq's
 * `disable`/`allow`/`prefer` are expressed by the transport choice itself
 * (`tcp::database` never sends an SSLRequest; `tcp::ssl::database` requires TLS).
 */
enum class ssl_verify_mode {
    none, ///< Encrypt only; do not verify the server certificate (default).
    full, ///< Verify the certificate chain and that it matches the host.
};

/**
 * @brief SCRAM channel binding, libpq's `channel_binding` and its three values (Huly QB-1283).
 *
 *   - `disable` -- never bind: SCRAM-SHA-256 with the gs2 header `n,,` (the client does not support binding), so a
 *     server whose certificate gives no TLS end-point hash (an Ed25519 certificate) is reachable over TLS; a server
 *     that offers SCRAM-SHA-256-PLUS alone is refused;
 *   - `prefer` -- bind when the server offers SCRAM-SHA-256-PLUS on a TLS link (refused when that link gives no
 *     end-point hash), `y,,` on TLS when it does not; the default in every build (in a build without TLS it binds
 *     nothing, as libpq's `disable`, its default there);
 *   - `require` -- the session is refused unless SCRAM-SHA-256-PLUS completes with a binding: a server that asks for
 *     any other method, or sends AuthenticationOk with no SASL exchange, is refused before the client answers it; on a
 *     link that is not TLS `connect()` is refused before anything is sent (this client's choice: libpq's documentation
 *     does not say when it fails there), and in a build without TLS `connect()` refuses it naming the build.
 *
 * SCRAM-SHA-256-PLUS offered on a link that is not TLS is refused whatever the value (libpq's rule: a proxy may have
 * stripped the encryption). The connection string carries it as a parameter: `...[database]?channel_binding=require`.
 */
enum class channel_binding_mode {
    disable, ///< Never bind.
    prefer,  ///< Bind when the server offers SCRAM-SHA-256-PLUS on a TLS link (default).
    require, ///< Refuse the session unless SCRAM-SHA-256-PLUS completes with a binding.
};

/**
 * @brief PostgreSQL connection options
 *
 * This structure contains all the parameters needed to establish a connection
 * to a PostgreSQL database server. It supports both TCP/IP and Unix socket
 * connections, with optional SSL encryption.
 */
struct connection_options {
    dbalias     alias;                                      /**< Database alias for convenient reference */
    std::string schema;                                     /**< Database connection schema. Currently supported are tcp and
                                                               socket (or unix, the same) */
    std::string uri;                                        /**< Database connection URI. `host:port` for tcp, `/path/to/file`
                                                               for socket */
    std::string  database;                                  /**< Database name to connect to */
    std::string  user;                                      /**< Database user name for authentication */
    std::string  password;                                  /**< Database user's password for authentication */
    qb::duration connect_timeout{std::chrono::seconds(10)}; /**< Connection timeout (default: 10s). */

    /**
     * @brief TLS certificate verification level for `ssl://` connections.
     * @details Defaults to `ssl_verify_mode::none` (encrypt without verifying),
     *          preserving this client's historical behavior. Set to
     *          `ssl_verify_mode::full` to require qb-io's chain + hostname
     *          verification before any data is exchanged. See @ref ssl_verify_mode.
     */
    ssl_verify_mode ssl_verify{ssl_verify_mode::none};

    /**
     * @brief Optional TLS material for `ssl://` connections — set programmatically: never part of the connection
     *        string, which carries `ssl_verify`, `channel_binding` and `require_auth` after the database.
     * @details Empty by default (system trust store, no client certificate):
     *          - `ssl_root_cert` — PEM CA file or directory trusted IN ADDITION to the system store
     *            (libpq `sslrootcert`); lets `ssl_verify_mode::full` validate against a private CA.
     *          - `ssl_cert` + `ssl_key` — PEM client certificate + private key for mutual TLS (libpq
     *            `sslcert`/`sslkey`); BOTH must be set to take effect. Paths are resolved cwd-then-exe-dir.
     */
    std::string ssl_root_cert; ///< Private CA (PEM file or dir) added to the trust store. Empty = system store only.
    std::string ssl_cert;      ///< Client certificate (PEM) for mTLS. Empty = no client certificate.
    std::string ssl_key;       ///< Client private key (PEM) for mTLS. Pairs with ssl_cert.

    // P1-1: Connection health check / keepalive settings
    int keepalive_interval{0}; /**< TCP keepalive interval in seconds (0 = disabled) */
    int keepalive_probes{3};   /**< Number of keepalive probes before considering dead */
    int keepalive_idle{60};    /**< Seconds of idle time before sending keepalive probes */

    // Appended after 3.3.0's fields: their offsets, and a positional aggregate initialisation of them, are unchanged.

    /**
     * @brief SCRAM channel binding, libpq's `channel_binding` (see @ref channel_binding_mode); default `prefer`. The
     *        connection string carries it: `...[database]?channel_binding=require` (Huly QB-1283).
     */
    channel_binding_mode channel_binding{channel_binding_mode::prefer};

    /**
     * @brief The authentication methods the client accepts, libpq's `require_auth` (Huly QB-1283).
     * @details A comma-separated list of libpq's method names -- `password` (cleartext), `md5`, `scram-sha-256`,
     *          `gss`, `sspi`, `oauth` (SASL OAUTHBEARER) and `none` (the server asks for no authentication) -- or of
     *          their negations (`!md5`: every method but those); positive and negative entries do not mix, none appears
     *          twice. Empty (the default): any method. A request outside it refuses the session BEFORE the client answers
     *          it -- nothing secret is sent; a SASL request is the method of the mechanism this client would run
     *          (SCRAM when offered, else OAUTHBEARER). A method allowed here that this client does not implement (gss,
     *          sspi, oauth) is refused all the same. Spaces around the commas are ignored (this client's leniency:
     *          libpq's documentation does not say). The connection string carries it:
     *          `...[database]?require_auth=scram-sha-256`; validated there and at connect() -- an unknown method, a mixed
     *          list, a repeated method is a refusal that names it.
     */
    std::string require_auth{};

    /**
     * @brief Generate an alias from connection parameters
     *
     * Creates a unique alias based on username, database and URI if one was not
     * explicitly provided. This ensures that each connection has a distinct
     * identifier.
     */
    void generate_alias();

    /**
     * @brief Parse a connection string into connection options
     *
     * Parses a formatted connection string into its component parts and returns
     * a populated connection_options structure. Supports various connection formats
     * including TCP, SSL, and Unix socket connections.
     *
     * @code{.cpp}
     * // Full options for a TCP connection
     * connection_options opts =
     * "aliasname=tcp://user:password@localhost:5432[database]"_pg;
     * // SSL connection over TCP
     * opts = "ssl://localhost:5432[database]"_pg;
     * // Connection via UNIX socket (`unix://` is the same)
     * opts = "socket:///tmp/.s.PGSQL.5432[database]"_pg;
     * @endcode
     *
     * After the database, a parameter list in libpq's URI form may follow: `?name=value&name=value`, the names
     * `channel_binding` (`disable`, `prefer`, `require`), `require_auth` (libpq's list) and `ssl_verify` (`none`,
     * `full`); then white space only. Every other field keeps its default. An unknown name, a value that is not one, a
     * name given twice, or any other text after the database is refused: a string that seems to carry an option is
     * never accepted and ignored (3.3.0 accepted and ignored any text there) (Huly QB-1283). A `=` in the user and the
     * password is sent as written, a socket's path keeps its own; elsewhere before the `]` it ends the optional alias or
     * is refused, as a `?` in the host and port or inside the brackets is, and a host with no [database] after it, or a
     * [database] with no `]`. White space before the `]` is stripped, as through 3.3.0. A string has
     * no escaping: the user cannot carry `:`, `@`, `[`; the password `@`, `[`; the database `]`, `=`, `?`; none white
     * space -- the struct's fields carry any byte, but a null one in the user, the database, or a password the server asks
     * for as text: the connection is refused then, naming it, before it is sent (Huly QB-1284).
     *
     * @param connstr The connection string to parse
     * @return A populated connection_options structure
     * @throws std::runtime_error If the connection string has invalid format, naming what is wrong
     * @see connstring
     */
    static connection_options parse(std::string const &connstr);
};

namespace detail {
/// Whether a scheme is a Unix socket's: `socket`, or `unix`, the name qb-io knows it by (Huly QB-1283).
[[nodiscard]] inline bool
unix_socket(std::string_view scheme) noexcept {
    return scheme == "socket" || scheme == "unix";
}
/// require_auth's methods, one bit each (libpq's names) (Huly QB-1283).
inline constexpr std::uint8_t auth_password = 1, auth_md5 = 2, auth_scram = 4, auth_gss = 8, auth_sspi = 16, auth_none = 32, auth_oauth = 64;
/// The methods a require_auth list accepts -- every one when it is empty -- by libpq's rules; `refusal` gets the words
/// that name what is wrong (left empty when the list is valid).
[[nodiscard]] std::uint8_t require_auth_methods(std::string const &list, std::string &refusal);
} // namespace detail

/**
 * @brief Transaction isolation levels for PostgreSQL
 *
 * The isolation level of a transaction determines what data the transaction
 * can see when other transactions are running concurrently. Higher isolation
 * levels provide stronger guarantees about transaction independence but may
 * reduce concurrency.
 *
 * For detailed information, see the
 * [PostgreSQL
 * documentation](http://www.postgresql.org/docs/current/static/sql-set-transaction.html)
 */
enum class isolation_level {
    read_committed,  /**< Each statement in the transaction sees only rows committed
                        before it began  (default) */
    repeatable_read, /**< All statements in the transaction see only rows committed
                        before the first query is executed */
    serializable     /**< All statements in the transaction see only rows committed before
                        the first query, and     transactions can only be committed if they
                        could be executed one at a     time */
};

/**
 * @brief Stream output operator for isolation level
 *
 * Converts an isolation level enum to its string representation for display or logging.
 *
 * @param os The output stream
 * @param val The isolation level to output
 * @return Reference to the output stream after writing
 */
::std::ostream &operator<<(::std::ostream &os, isolation_level val);

/**
 * @brief Transaction mode configuration
 *
 * Specifies the behavior of a database transaction, including its isolation level,
 * read-only status, and deferrable property. These settings affect the transaction's
 * consistency guarantees and performance characteristics.
 */
struct transaction_mode {
    isolation_level isolation  = isolation_level::read_committed; /**< Isolation level for the transaction */
    bool            read_only  = false;                           /**< Whether the transaction is read-only (no writes allowed) */
    bool            deferrable = false;                           /**< Whether the transaction is deferrable (only applies to
                                                                     serializable transactions) */

    /**
     * @brief Default constructor
     *
     * Creates a transaction mode with default settings (read_committed, read-write,
     * non-deferrable).
     */
    constexpr transaction_mode() {}

    /**
     * @brief Constructor with explicit parameters
     *
     * Creates a transaction mode with the specified isolation level, read-only flag,
     * and deferrable flag.
     *
     * @param i The isolation level for the transaction
     * @param ro Whether the transaction is read-only (true) or read-write (false)
     * @param def Whether the transaction is deferrable (true) or non-deferrable (false)
     */
    explicit constexpr transaction_mode(isolation_level i, bool ro = false, bool def = false)
        : isolation{i}
        , read_only{ro}
        , deferrable{def} {}
};

/**
 * @brief Stream output operator for transaction mode
 *
 * Converts a transaction mode structure to its string representation for display or
 * logging.
 *
 * @param os The output stream
 * @param val The transaction mode to output
 * @return Reference to the output stream after writing
 */
::std::ostream &operator<<(::std::ostream &os, transaction_mode const &val);

/**
 * @brief Render a transaction mode as its SQL clause string.
 *
 * Convenience wrapper around `operator<<`: returns the same text that the stream
 * operator would write (e.g. " ISOLATION LEVEL serializable, READ ONLY"). Only
 * non-default settings are emitted, so a default-constructed mode yields an empty
 * string.
 *
 * @param val The transaction mode to render
 * @return The SQL transaction-mode clause as a string
 */
::std::string to_string(transaction_mode const &val);

/**
 * @brief Description of a field returned by the PostgreSQL backend
 *
 * This structure contains metadata about a column in a query result set,
 * including its name, data type, and format. This information is used for
 * properly interpreting and converting the field data.
 */
struct field_description {
    /**
     * @brief The field name.
     *
     * The column name or alias as returned by the query.
     */
    std::string name;

    /**
     * @brief The table OID that the field belongs to
     *
     * If the field can be identified as a column of a specific table,
     * this contains the object ID of the table; otherwise zero.
     */
    integer table_oid;

    /**
     * @brief The column number in the source table
     *
     * If the field can be identified as a column of a specific table,
     * this contains the attribute number of the column; otherwise zero.
     */
    smallint attribute_number;

    /**
     * @brief The object ID of the field's data type
     *
     * Identifies the PostgreSQL data type of the field, which is used
     * for type conversion and formatting.
     */
    oid type_oid;

    /**
     * @brief The data type size in bytes
     *
     * The storage size of the data type (see pg_type.typlen).
     * Note that negative values denote variable-width types.
     */
    smallint type_size;

    /**
     * @brief The type modifier for interpretation
     *
     * The type modifier (see pg_attribute.atttypmod) provides additional
     * type-specific information, such as precision and scale for numeric types
     * or length limits for string types.
     */
    integer type_mod;

    /**
     * @brief The format code for field data
     *
     * Indicates whether the field data is in text (0) or binary (1) format.
     * Describe('S') always sends 0 here; after extended-query execute the client sets
     * this to match the per-column result formats sent in Bind (see
     * `sync_field_format_codes_with_extended_query_bind`).
     */
    protocol_data_format format_code;

    /**
     * @brief Maximum size of the field in bytes
     *
     * The maximum storage size for the field data in the result set.
     */
    integer max_size;
};

/**
 * @brief Collection of field descriptions for a query result
 *
 * Contains metadata for all columns in a query result set, describing
 * the structure of the data returned by a query.
 */
using row_description_type = std::vector<field_description>;

/**
 * @brief True if we request PostgreSQL BINARY transfer for this column in Bind.
 *
 * Describe('S') leaves format_code 0; we choose per-column result formats in Bind.
 *
 * OPT-IN whitelist: binary is requested ONLY for the OIDs this module has a verified
 * binary decoder for; everything else falls through to TEXT and is read via the text
 * decoders (e.g. std::string). This is deliberately the inverse of a denylist: an
 * unknown or not-yet-decodable type degrades to its readable text form instead of
 * letting raw binary bytes reach the std::string decoder and produce garbage. To add
 * binary support for a new type: implement its TypeConverter::from_binary, then add
 * its OID here.
 */
[[nodiscard]] inline bool
type_oid_prefers_binary_result_format(oid const t) noexcept {
    switch (static_cast<int>(t)) {
        // Integers / floats / bool
        case static_cast<int>(oid::boolean):
        case static_cast<int>(oid::int2):
        case static_cast<int>(oid::int4):
        case static_cast<int>(oid::int8):
        case static_cast<int>(oid::float4):
        case static_cast<int>(oid::float8):
        // Exact numeric (binary digit-array codec)
        case static_cast<int>(oid::numeric):
        // Binary blob / uuid / structured binary json
        case static_cast<int>(oid::bytea):
        case static_cast<int>(oid::uuid):
        case static_cast<int>(oid::jsonb):
        // Temporal (binary decoders for all of these)
        case static_cast<int>(oid::timestamp):
        case static_cast<int>(oid::timestamptz):
        case static_cast<int>(oid::date):
        case static_cast<int>(oid::time):
        case static_cast<int>(oid::timetz):
        case static_cast<int>(oid::interval):
        // 1-D arrays with a std::vector<T> decoder
        case static_cast<int>(oid::boolean_array):
        case static_cast<int>(oid::int2_array):
        case static_cast<int>(oid::int4_array):
        case static_cast<int>(oid::int8_array):
        case static_cast<int>(oid::float4_array):
        case static_cast<int>(oid::float8_array):
        case static_cast<int>(oid::text_array):
        case static_cast<int>(oid::uuid_array):
        case static_cast<int>(oid::timestamptz_array):
        case static_cast<int>(oid::numeric_array):
        case static_cast<int>(oid::json_array):
        case static_cast<int>(oid::jsonb_array):
            return true;
        default:
            // text/varchar/bpchar/name/json/xml, network/bit/geometric/range/reg*/money,
            // and every other OID: request text and read as the text representation.
            return false;
    }
}

/**
 * @brief Set `format_code` on each field to match `ExecuteQuery` Bind result formats.
 */
inline void
sync_field_format_codes_with_extended_query_bind(row_description_type &desc) {
    for (field_description &fd : desc) {
        fd.format_code = type_oid_prefers_binary_result_format(fd.type_oid) ? protocol_data_format::Binary : protocol_data_format::Text;
    }
}

//@{
/** @name Forward declarations */
/**
 * @brief Forward declaration of the resultset class
 *
 * Represents the results of a database query, containing rows and fields.
 */
class resultset;

/**
 * @brief Forward declaration of the basic_connection class
 *
 * Represents a connection to a PostgreSQL database server.
 */
class basic_connection;

/**
 * @brief Namespace containing error classes for PostgreSQL operations
 */
namespace error {
/**
 * @brief Base class for all database errors
 *
 * Provides common functionality for PostgreSQL error handling.
 */
class db_error;

/**
 * @brief Error related to database connection failures
 *
 * Thrown when connection establishment fails or an existing connection is lost.
 */
class connection_error;

/**
 * @brief Error related to query execution failures
 *
 * Thrown when a query cannot be executed or returns an error from the server.
 */
class query_error;
} // namespace error
//@}

//@{
/** @name Pointer types */
/**
 * @brief Shared pointer to a connection object
 *
 * Used for reference-counted management of database connections.
 */
using connection_ptr = std::shared_ptr<basic_connection>;
//@}

/**
 * @brief Client configuration options
 *
 * Hash map of key-value pairs for configuring client behavior.
 * Uses qb::unordered_map for O(1) average-case lookup.
 */
using client_options_type = qb::unordered_map<std::string, std::string>;

/**
 * @brief Sequence of PostgreSQL type OIDs
 *
 * Used for parameter types in prepared statements.
 */
using type_oid_sequence = std::vector<oid>;

/**
 * @brief Simple callback with no parameters
 *
 * Used for notification of events without data.
 */
using simple_callback = std::function<void()>;

/**
 * @brief Callback for error handling
 *
 * Called when a database error occurs to provide custom error handling.
 */
using error_callback = std::function<void(error::db_error const &)>;

/**
 * @brief Callback for query errors
 *
 * Called specifically for errors that occur during query execution.
 */
using query_error_callback = std::function<void(error::query_error const &)>;

/**
 * @brief Namespace containing connection option constants
 *
 * Standard option names for connection configuration.
 * Defined as inline constexpr string_view to avoid ODR violations
 * when this header is included in multiple translation units.
 */
namespace options {

/** @brief Database server hostname or IP address */
inline constexpr std::string_view HOST = "host";

/** @brief Database server port number */
inline constexpr std::string_view PORT = "port";

/** @brief Database user name for authentication */
inline constexpr std::string_view USER = "user";

/** @brief Database name to connect to */
inline constexpr std::string_view DATABASE = "database";

/** @brief Character encoding for client-server communication */
inline constexpr std::string_view CLIENT_ENCODING = "client_encoding";

/** @brief Application name for identification in server logs */
inline constexpr std::string_view APPLICATION_NAME = "application_name";

} // namespace options

namespace detail {

/// The number a text is, or none: blanks around it and one sign before it are read, as the server reads its own input, and
/// anything else beside it refuses it (Huly QB-1339). "12.75" is no integer, "10.0.0.1" no number.
template <typename T>
[[nodiscard]] std::optional<T>
whole_number(std::string_view text) noexcept {
    std::size_t used  = 0;
    auto        value = qb::to_number_prefix<T>(text, &used);
    if (value && text.find_first_not_of(" \t\n\v\f\r", used) != std::string_view::npos)
        value.reset();
    return value;
}

} // namespace detail

} // namespace pg
} // namespace qb

/**
 * @brief User-defined literal for creating a database alias
 *
 * Allows creating database aliases with a convenient syntax.
 *
 * @code{.cpp}
 * auto alias = "mydb"_db;
 * @endcode
 *
 * @param str The string literal to convert
 * @param n The length of the string literal
 * @return A database alias object
 */
qb::pg::dbalias operator""_db(const char *str, size_t n);

/**
 * @brief User-defined literal for PostgreSQL connection strings
 *
 * Parses a connection string literal into a connection_options structure.
 * This provides a convenient syntax for creating connection options.
 *
 * @code{.cpp}
 * // Full options for a TCP connection
 * connection_options opts = "aliasname=tcp://user:password@localhost:5432[database]"_pg;
 * // SSL connection over TCP
 * opts = "ssl://localhost:5432[database]"_pg;
 * // Connection via UNIX socket (`unix://` is the same)
 * opts = "socket:///tmp/.s.PGSQL.5432[database]"_pg;
 * @endcode
 *
 * @param str The connection string literal to parse
 * @param n The length of the string literal
 * @return A populated connection_options structure
 * @throws std::runtime_error If the connection string has invalid format
 */
qb::pg::connection_options operator""_pg(const char *str, size_t n);

#endif /* QBM_PGSQL_NOT_QB_COMMON_H */
