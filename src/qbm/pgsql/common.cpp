/**
 * @file common.cpp
 * @brief Implementation of common PostgreSQL client utilities
 *
 * This file implements the functionality declared in common.h, including:
 * - Connection string parsing
 * - Transaction isolation level conversions
 * - User-defined literals for database connections
 *
 * @note Portions of this code adapted from project: https://github.com/zmij/pg_async.git
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include <algorithm>
#include <array>
#include <exception>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <qb/io/system/sys__socket.h>

#include "./common.h"

namespace qb {
namespace pg {

namespace {
/**
 * @brief Mapping from isolation level enum values to their string representations
 *
 * OPTIMIZED: Replaced std::map (3 elements, O(log n) + allocations) with
 * std::array and linear search (O(n) but much faster for tiny n, no allocations).
 *
 * For only 3 elements, linear search is significantly faster than tree lookups.
 */
struct IsolationLevelEntry {
    isolation_level level;
    const char     *name;
};

constexpr std::array<IsolationLevelEntry, 3> ISOLATION_TO_STRING{{
    {isolation_level::read_committed, "read committed"},
    {isolation_level::repeatable_read, "repeatable read"},
    {isolation_level::serializable, "serializable"},
}};

/**
 * @brief Linear search for isolation level name
 *
 * @param val Isolation level to find
 * @return Pointer to name if found, nullptr otherwise
 */
constexpr const char *
isolation_level_name(isolation_level val) {
    for (const auto &entry : ISOLATION_TO_STRING) {
        if (entry.level == val) {
            return entry.name;
        }
    }
    return nullptr;
}
} // namespace

/**
 * @brief Output stream operator for isolation_level enum
 *
 * Converts an isolation level to its string representation for display purposes.
 *
 * @param os The output stream
 * @param val The isolation level value to output
 * @return Reference to the output stream for chaining
 */
::std::ostream &
operator<<(::std::ostream &os, isolation_level val) {
    std::ostream::sentry s(os);
    if (s) {
        if (const char *name = isolation_level_name(val)) {
            os << name;
        } else {
            os << "Unknown transaction isolation level " << static_cast<int>(val);
        }
    }
    return os;
}

/**
 * @brief Output stream operator for transaction_mode
 *
 * Converts a transaction mode to its SQL representation for inclusion in
 * BEGIN/START TRANSACTION statements. Only outputs non-default values to
 * keep the resulting SQL concise.
 *
 * @param os The output stream
 * @param val The transaction mode to output
 * @return Reference to the output stream for chaining
 */
::std::ostream &
operator<<(::std::ostream &os, transaction_mode const &val) {
    ::std::ostream::sentry s(os);
    if (s)
        os << to_string(val);
    return os;
}

// By a string, never a stream: a stream keeps a refused allocation to itself, and a BEGIN whose text is cut short opens
// the block in another mode than the one asked for (Huly QB-1284).
::std::string
to_string(transaction_mode const &val) {
    ::std::string text;
    if (val.isolation != isolation_level::read_committed) {
        text += " ISOLATION LEVEL ";
        if (const char *name = isolation_level_name(val.isolation))
            text += name;
        else
            text += "Unknown transaction isolation level " + ::std::to_string(static_cast<int>(val.isolation));
    }
    if (val.read_only)
        text += text.empty() ? " READ ONLY" : ", READ ONLY";
    if (val.deferrable)
        text += text.empty() ? " DEFERRABLE" : ", DEFERRABLE";
    return text;
}

/**
 * @brief Parser for PostgreSQL connection strings
 *
 * This class implements a state machine for parsing connection strings in
 * the following formats:
 * - "aliasname=tcp://user:password@localhost:5432[database]"
 * - "ssl://localhost:5432[database]"
 * - "socket:///tmp/.s.PGSQL.5432[database]", or "unix://...", the same
 *
 * The parser extracts the connection parameters (alias, schema, user, password,
 * URI, and database name) from the string and populates a connection_options
 * structure with them.
 */
struct connect_string_parser {
    /**
     * @brief States for the connection string parser state machine
     *
     * These states track the current position within the connection string
     * to correctly parse each component.
     */
    enum state_type {
        alias,         /**< Parsing the optional alias name */
        schema,        /**< Parsing the connection schema (tcp, ssl, socket) */
        schema_slash1, /**< Expecting first slash after schema (in schema://) */
        schema_slash2, /**< Expecting second slash after schema (in schema://) */
        user,          /**< Parsing the username */
        password,      /**< Parsing the password */
        url,           /**< Parsing the host:port or socket path */
        database,      /**< Parsing the database name */
        done,          /**< Parsing completed */
    } state;

    /**
     * @brief Constructor initializes parser to start in alias state
     */
    connect_string_parser()
        : state(alias) {}

    /**
     * @brief Apply the options after the database name.
     *
     * Read the query parameters in order. Each name may appear once.
     * An empty suffix or trailing whitespace leaves the options unchanged.
     * A parameter without a name or an equals sign is invalid.
     *
     * @param opts Connection options to update.
     * @param rest Text following the closing bracket.
     * @throws std::runtime_error for an invalid suffix or option.
     */
    /// After the database: white space only, or `?name=value&...` (libpq's URI form) then white space.
    static void
    apply_parameters(connection_options &opts, std::string_view rest) {
        while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back())))
            rest.remove_suffix(1);
        if (rest.empty())
            return;
        if (rest.front() != '?')
            throw std::runtime_error("invalid connection string: unexpected text after the database: \"" + std::string{rest} + "\"");
        rest.remove_prefix(1);
        if (rest.empty())
            throw std::runtime_error("invalid connection string: an empty parameter list after '?'");
        bool seen_channel_binding = false, seen_require_auth = false, seen_ssl_verify = false;
        for (;;) {
            const auto             amp  = rest.find('&');
            const std::string_view item = rest.substr(0, amp);
            const auto             eq   = item.find('=');
            if (eq == std::string_view::npos || eq == 0)
                throw std::runtime_error("invalid connection string: the parameter \"" + std::string{item} + "\" is not name=value");
            const std::string_view name = item.substr(0, eq), value = item.substr(eq + 1);
            auto                   once = [&name](bool &seen) {
                if (std::exchange(seen, true))
                    throw std::runtime_error("invalid connection string: the parameter " + std::string{name} + " is given twice");
            };
            if (name == "channel_binding") {
                once(seen_channel_binding);
                if (value == "disable")
                    opts.channel_binding = channel_binding_mode::disable;
                else if (value == "prefer")
                    opts.channel_binding = channel_binding_mode::prefer;
                else if (value == "require")
                    opts.channel_binding = channel_binding_mode::require;
                else
                    throw std::runtime_error("invalid connection string: channel_binding=" + std::string{value}
                                             + " (disable, prefer or require)");
            } else if (name == "require_auth") {
                once(seen_require_auth);
                std::string refusal;
                (void) detail::require_auth_methods(std::string{value}, refusal);
                if (!refusal.empty())
                    throw std::runtime_error("invalid connection string: " + refusal);
                opts.require_auth = std::string{value};
            } else if (name == "ssl_verify") {
                once(seen_ssl_verify);
                if (value == "none")
                    opts.ssl_verify = ssl_verify_mode::none;
                else if (value == "full")
                    opts.ssl_verify = ssl_verify_mode::full;
                else
                    throw std::runtime_error("invalid connection string: ssl_verify=" + std::string{value} + " (none or full)");
            } else {
                throw std::runtime_error("invalid connection string: unknown parameter \"" + std::string{name}
                                         + "\" (channel_binding, require_auth, ssl_verify)");
            }
            if (amp == std::string_view::npos)
                return;
            rest.remove_prefix(amp + 1);
        }
    }

    /// Whether `text` is an IPv6 address as written, its zone (`%en0`) aside.
    [[nodiscard]] static bool
    ipv6_literal(std::string text) {
        if (auto zone = text.find('%'); zone != std::string::npos)
            text.resize(zone);
        in6_addr address{};
        return !text.empty() && qb::io::inet::ip::compat::inet_pton(AF_INET6, text.c_str(), &address) == 1;
    }

    /// A socket's path, which begins with `/`: the one place before the `[` that keeps a `=` (Huly QB-1283).
    [[nodiscard]] static bool
    socket_path(connection_options const &opts, std::string const &text) noexcept {
        return detail::unix_socket(opts.schema) && text.rfind('/', 0) == 0;
    }

    /// The host and port, read before the `[`: a `?` list there would be dropped, as a `=` would in a host name -- refused,
    /// naming the place; a socket's path that begins with `/` keeps its `=`. An IPv6 address is read with its last group
    /// as the port: what is left that is no address, or a port that is none (empty, 0, past 65535), is refused, each
    /// with its own sentence naming the form that is read (Huly QB-1283).
    static void
    refuse_in_host(connection_options const &opts, std::string const &host) {
        if (host.find('?') != std::string::npos)
            throw std::runtime_error("invalid connection string: a '?' list in the host and port -- parameters go after the ']'");
        if (host.find('=') != std::string::npos && !socket_path(opts, host))
            throw std::runtime_error("invalid connection string: a '=' in the host and port -- a '=' is kept only in the user, the "
                                     "password and a socket's path that begins with '/'");
        if (!detail::unix_socket(opts.schema) && std::count(host.begin(), host.end(), ':') >= 2) {
            const auto        last    = host.rfind(':');
            const std::string port    = host.substr(last + 1);
            const bool        address = ipv6_literal(host.substr(0, last));
            const bool digits = !port.empty() && port.size() <= 5
                                && std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; }) && std::stoul(port) >= 1
                                && std::stoul(port) <= 65535;
            if (!address) // `::1[db]`: with its last group read as the port, what is left is no address
                throw std::runtime_error("invalid connection string: \"" + host.substr(0, last)
                                         + "\" is no IPv6 address once its last group is read as the port -- an IPv6 address is "
                                           "written with its port last: user:password@::1:5432[database]");
            if (!digits)
                throw std::runtime_error("invalid connection string: an IPv6 address with no valid port (1 to 65535) after its last "
                                         "':' -- user:password@::1:5432[database]");
        }
    }

    connection_options
    operator()(std::string const &literal) {
        std::string        current;
        connection_options opts;
        for (auto p = literal.begin(); p != literal.end(); ++p) {
            switch (state) {
                case schema_slash1:
                case schema_slash2:
                    if (*p != '/')
                        throw std::runtime_error("invalid connection string");
                    state = static_cast<state_type>(state + 1);
                    break;
                default: {
                    if (*p == '=') {
                        // The optional alias ends at its `=`; in the user and the password a `=` is theirs, sent as
                        // written; anywhere else before the `]` -- through 3.3.0 dropped, neither kept nor acted on --
                        // it is refused, naming the place (Huly QB-1283).
                        if (state == alias) {
                            opts.alias.swap(current);
                            state = schema;
                        } else if (state == user || state == password || (state == url && socket_path(opts, current))) {
                            current.push_back(*p); // and in a socket's path after credentials, as without them
                        } else {
                            throw std::runtime_error(std::string{"invalid connection string: a '=' "}
                                                     + (state == schema     ? "after the alias's (a second alias?)"
                                                        : state == database ? "inside [database] (parameters go after the ']')"
                                                                            : "in the host and port")
                                                     + " -- a '=' is kept only in the user, the password and a socket's path that "
                                                       "begins with '/'");
                        }
                    } else if (*p == '?' && (state == url || state == database)) {
                        // Parameters are read after the `]` only: anywhere else they would be accepted and ignored.
                        throw std::runtime_error(state == database
                                                     ? "invalid connection string: a '?' inside [database] -- parameters go after the ']'"
                                                     : "invalid connection string: a '?' list in the host and port -- parameters go after "
                                                       "the ']'");
                    } else if (*p == ':') {
                        // current string is a scheme or a user or host
                        switch (state) {
                            case alias:
                            case schema:
                                opts.schema.swap(current);
                                state = schema_slash1;
                                break;
                            case user:
                                opts.user.swap(current);
                                state = password;
                                break;
                            case url:
                                current.push_back(*p);
                                break;
                            default:
                                current.push_back(*p);
                                break;
                        }
                    } else if (*p == '@') {
                        // current string is a user or a password
                        switch (state) {
                            case user:
                                opts.user.swap(current);
                                state = url;
                                break;
                            case password:
                                opts.password.swap(current);
                                state = url;
                                break;
                            default:
                                current.push_back(*p);
                                break;
                        }
                    } else if (*p == '[') {
                        switch (state) {
                            case user:
                            case url:
                                refuse_in_host(opts, current);
                                opts.uri.swap(current);
                                state = database;
                                break;
                            case password:
                                opts.uri.swap(opts.user);
                                opts.uri.push_back(':');
                                opts.uri += current;
                                current.clear();
                                refuse_in_host(opts, opts.uri);
                                state = database;
                                break;
                            default:
                                current.push_back(*p);
                                break;
                        }
                    } else if (*p == ']') {
                        // current string is database
                        if (state == database) {
                            // `[::1]:5432[db]`, `[::1][db]`: an IPv6 address in brackets, read as a database with no host
                            // before it. The form that reaches it -- through 3.3.0 and since -- has no brackets, its port
                            // last. Brackets that hold no address (`[db]:5432`) are the generic refusal's.
                            if (opts.uri.empty() && ipv6_literal(current))
                                throw std::runtime_error("invalid connection string: an IPv6 address in brackets -- write it without "
                                                         "brackets, its port last: user:password@::1:5432[database]");
                            opts.database.swap(current);
                            state = done;
                            // What follows the database: its parameters, then white space -- never text accepted and
                            // ignored, as it was through 3.3.0 (Huly QB-1283).
                            apply_parameters(opts, std::string_view{literal}.substr(static_cast<std::size_t>(p - literal.begin()) + 1));
                            return opts;
                        } else {
                            current.push_back(*p);
                        }
                    } else if (!std::isspace(static_cast<unsigned char>(*p))) {
                        // Add any non-whitespace character to the current token.
                        // Cast to unsigned char first: passing a negative char (a high-bit
                        // byte in a password/database name) to std::isspace is undefined
                        // behavior and could misclassify it as space and drop it.
                        current.push_back(*p);
                    }
                }
            }
        }
        if (state == schema_slash1 || state == schema_slash2)
            throw std::runtime_error("invalid connection string");
        // The string ended before its `]`. A host read and no [database] after it, or a [database] with no `]`: what was
        // read would be dropped -- refused, as a '?' list there is (Huly QB-1283).
        if (state == database)
            throw std::runtime_error("invalid connection string: a [database] with no ']'");
        if (state == user || state == password || state == url) {
            refuse_in_host(opts, state == password ? opts.user + ":" + current : current);
            if (!current.empty() || state == password)
                throw std::runtime_error("invalid connection string: a host with no [database] after it -- host:port[database]");
        }
        return opts;
    }
};

/**
 * @brief Generates a default alias for a connection from its parameters
 *
 * Creates a unique identifier for the connection based on user, URI, and database
 * when no explicit alias is provided. The generated alias has the format:
 * "user@uri[database]".
 */
void
connection_options::generate_alias() {
    alias = user + "@" + uri + "[" + database + "]";
}

/**
 * @brief Parses a connection string into a connection_options structure
 *
 * This static method delegates to the connect_string_parser class to process
 * the connection string and extract the connection parameters.
 *
 * @param literal The connection string to parse
 * @return A populated connection_options structure
 */
connection_options
connection_options::parse(std::string const &literal) {
    return connect_string_parser()(literal);
}

std::uint8_t
detail::require_auth_methods(std::string const &list, std::string &refusal) {
    refusal.clear();
    if (list.empty())
        return 0xff;
    std::uint8_t named   = 0;
    bool         negated = false, positive = false;
    std::size_t  from = 0;
    for (;;) {
        const auto       comma = list.find(',', from);
        std::string_view entry{list.data() + from, (comma == std::string::npos ? list.size() : comma) - from};
        while (!entry.empty() && entry.front() == ' ')
            entry.remove_prefix(1);
        while (!entry.empty() && entry.back() == ' ')
            entry.remove_suffix(1);
        const bool negation = !entry.empty() && entry.front() == '!';
        if (negation)
            entry.remove_prefix(1);
        const std::uint8_t method = entry == "password"        ? auth_password
                                    : entry == "md5"           ? auth_md5
                                    : entry == "scram-sha-256" ? auth_scram
                                    : entry == "gss"           ? auth_gss
                                    : entry == "sspi"          ? auth_sspi
                                    : entry == "none"          ? auth_none
                                    : entry == "oauth"         ? auth_oauth
                                                               : 0;
        if (method == 0) {
            refusal = "invalid require_auth method: \"" + std::string{entry} + "\" in require_auth=" + list;
            return 0;
        }
        if ((negation && positive) || (!negation && negated)) {
            refusal = "require_auth=" + list + ": negative and positive methods cannot be mixed";
            return 0;
        }
        if (named & method) {
            refusal = "require_auth=" + list + ": the method \"" + std::string{entry} + "\" is named more than once";
            return 0;
        }
        named |= method;
        (negation ? negated : positive) = true;
        if (comma == std::string::npos)
            break;
        from = comma + 1;
    }
    return negated ? static_cast<std::uint8_t>(0xff & ~named) : named;
}

} // namespace pg
} // namespace qb

/**
 * @brief User-defined literal for creating a database alias
 *
 * Allows creating database aliases with a convenient syntax:
 * ```cpp
 * auto alias = "mydb"_db;
 * ```
 *
 * @param v The string literal to convert to a database alias
 * The compiler supplies a length as well. This overload ignores it.
 * @return A new database alias object containing the specified string
 */
qb::pg::dbalias
operator""_db(const char *v, size_t) {
    return qb::pg::dbalias{std::string{v}};
}

/**
 * @brief User-defined literal for creating connection options from a string
 *
 * Allows creating connection options with a convenient syntax:
 * ```cpp
 * auto opts = "tcp://user:password@localhost:5432[database]"_pg;
 * ```
 *
 * @param literal The connection string to parse
 * The compiler supplies a length as well. This overload ignores it.
 * @return A new connection_options object populated from the connection string
 */
qb::pg::connection_options
operator""_pg(const char *literal, size_t) {
    return qb::pg::connection_options::parse(literal);
}