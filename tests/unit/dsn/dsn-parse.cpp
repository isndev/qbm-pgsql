/**
 * @file unit/dsn/dsn-parse.cpp
 * @brief Unit tests for the PostgreSQL DSN / connection-string parser.
 *
 * Pure logic, daemon-free, parallel-safe: exercises
 * `qb::pg::detail::connection_options::parse` (and the `_pg` literal that wraps it)
 * with zero I/O — no `qb::Main`, no event loop, no `RESOURCE_LOCK`. Split out of the
 * tier-mixing `test-connection.cpp` (whose other 9 cases are live-PG integration) and
 * co-located with the other unit parsers (the unit tier: no socket, no event loop).
 *
 * Coverage:
 *  - the full grammar: `alias=`, `schema://`, `user:password@`, `host:port`, `[database]`;
 *  - the high-bit-byte regression (`std::isspace` UB on a negative `char`);
 *  - whitespace stripping inside tokens;
 *  - schema-only / no-credentials / socket forms;
 *  - keepalive + timeout + ssl-verify defaults (so a future change can't silently drift);
 *  - malformed DSN rejection (the `schema_slash` states throw).
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <chrono>
#include <gtest/gtest.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"

using namespace qb::pg;

namespace {

[[nodiscard]] connection_options
parse(std::string const &dsn) {
    return connection_options::parse(dsn);
}

/// A positional aggregate initialisation of the fields 3.3.0 had, as 3.3.0 allowed it: the two options are APPENDED after
/// them, so it compiles as it did and gives each field what it gave. At namespace scope: a field
/// inserted or moved before `keepalive_idle` is a compile error of this file.
const connection_options kAsIn330{
    dbalias{std::string{"primary"}}, "tcp",    "127.0.0.1:5432", "shop",       "bob", "pw", std::chrono::seconds(5),
    ssl_verify_mode::full,           "ca.pem", "client.pem",     "client.key", 30,    4,    90
};

/// What parse() refuses, and the words that name it.
[[nodiscard]] std::string
refusal_of(std::string const &dsn) {
    try {
        (void) connection_options::parse(dsn);
    } catch (std::runtime_error const &e) {
        return e.what();
    }
    return "<accepted>";
}

} // namespace

// ---------------------------------------------------------------------------
// Full-grammar happy path
// ---------------------------------------------------------------------------

/// Every grammar field is split out of a fully-specified `alias=tcp://user:pw@host:port[db]`.
TEST(DsnParse, FullTcpDsnWithAliasUserPasswordHostPortDatabase) {
    const auto opts = parse("myalias=tcp://bob:s3cret@db.example.com:6543[shop]");

    EXPECT_EQ(opts.alias, "myalias");
    EXPECT_EQ(opts.schema, "tcp");
    EXPECT_EQ(opts.user, "bob");
    EXPECT_EQ(opts.password, "s3cret");
    EXPECT_EQ(opts.uri, "db.example.com:6543");
    EXPECT_EQ(opts.database, "shop");
}

/// No alias prefix: the first token is the schema, not the alias.
TEST(DsnParse, NoAliasYieldsEmptyAliasAndSchemaFirst) {
    const auto opts = parse("tcp://test:test@localhost:5432[test]");

    EXPECT_TRUE(opts.alias.empty());
    EXPECT_EQ(opts.schema, "tcp");
    EXPECT_EQ(opts.user, "test");
    EXPECT_EQ(opts.password, "test");
    EXPECT_EQ(opts.uri, "localhost:5432");
    EXPECT_EQ(opts.database, "test");
}

/// `user@host` with no `:password` — the user is taken on the `@`, password stays empty.
TEST(DsnParse, UserWithoutPasswordLeavesPasswordEmpty) {
    const auto opts = parse("tcp://alice@localhost:5432[shop]");

    EXPECT_EQ(opts.user, "alice");
    EXPECT_TRUE(opts.password.empty());
    EXPECT_EQ(opts.uri, "localhost:5432");
    EXPECT_EQ(opts.database, "shop");
}

/// No credentials at all: `schema://host:port[db]` — the host token lands directly in `uri`.
TEST(DsnParse, NoCredentialsHostGoesToUri) {
    const auto opts = parse("tcp://localhost:5432[postgres]");

    EXPECT_TRUE(opts.user.empty());
    EXPECT_TRUE(opts.password.empty());
    EXPECT_EQ(opts.uri, "localhost:5432");
    EXPECT_EQ(opts.database, "postgres");
}

/// UNIX-socket form: the path (slashes/colons) is preserved verbatim in `uri`.
TEST(DsnParse, SocketSchemaPreservesPathInUri) {
    const auto opts = parse("socket:///var/run/postgresql:5432[appdb]");

    EXPECT_EQ(opts.schema, "socket");
    EXPECT_EQ(opts.uri, "/var/run/postgresql:5432");
    EXPECT_EQ(opts.database, "appdb");
}

/// A Unix socket's scheme has two spellings, `socket` and `unix` (qb-io's), read by one rule: the path is kept as it is
/// written, its `=` and its `:` -- two in the directory a Cloud SQL proxy makes, which no address holds -- with
/// credentials before it or not, and the scheme is the one the string wrote (Huly QB-1283).
TEST(DsnParse, AUnixSocketsPathIsKeptByEitherSpellingOfItsScheme) {
    for (std::string const scheme : {"socket", "unix"})
        for (std::string const path : {"/tmp/.s.PGSQL.5432", "/tmp/a=b/.s.PGSQL.5432", "/cloudsql/project:region:instance/.s.PGSQL.5432"})
            for (std::string const credentials : {"", "u:p@"}) {
                const std::string dsn = scheme + "://" + credentials + path + "[db]";
                SCOPED_TRACE(dsn);
                connection_options opts;
                ASSERT_NO_THROW(opts = parse(dsn));
                EXPECT_EQ(opts.schema, scheme);
                EXPECT_EQ(opts.uri, path);
                EXPECT_EQ(opts.database, "db");
                EXPECT_EQ(opts.user, credentials.empty() ? "" : "u");
            }
    EXPECT_NE(refusal_of("unix:///tmp/.s.PGSQL.5432?require_auth=none[db]").find("a '?' list in the host and port"), std::string::npos);
    EXPECT_NE(refusal_of("unix://u:p@tmp/a=b[db]").find("a socket's path that begins with '/'"), std::string::npos);
}

/// `ssl://` is a valid schema string (verification mode itself defaults to `none`).
TEST(DsnParse, SslSchemaParsedAsSchemaString) {
    const auto opts = parse("ssl://localhost:5432[secure]");

    EXPECT_EQ(opts.schema, "ssl");
    EXPECT_EQ(opts.uri, "localhost:5432");
    EXPECT_EQ(opts.database, "secure");
    // Parser does NOT promote ssl:// to ssl_verify::full — that is a caller decision.
    EXPECT_EQ(opts.ssl_verify, ssl_verify_mode::none);
}

// ---------------------------------------------------------------------------
// Byte-fidelity regressions
// ---------------------------------------------------------------------------

/**
 * @brief DSN parsing must preserve high-bit bytes in credentials.
 *
 * The parser skipped whitespace via `std::isspace(*p)` on a plain `char`; a high-bit
 * byte (e.g. 0xC3 in a non-ASCII password) is negative, and passing a negative value to
 * `std::isspace` is UB that, depending on the libc ctype table, can misclassify the byte
 * as whitespace and silently drop it. The fix casts to `unsigned char` first; this guards
 * the byte-for-byte round trip (regression from `test-connection.cpp`).
 */
TEST(DsnParse, PreservesHighBitBytesInPassword) {
    const std::string password = std::string("p\xC3\xA9ss"); // "péss" in UTF-8
    const std::string dsn      = "tcp://user:" + password + "@localhost:5432[db]";

    const auto opts = parse(dsn);

    EXPECT_EQ(opts.user, "user");
    EXPECT_EQ(opts.password, password);
    EXPECT_EQ(opts.password.size(), 5u); // 'p' 0xC3 0xA9 's' 's' — high bit not dropped
    EXPECT_EQ(opts.database, "db");
}

/// A high-bit byte in the *database* name survives too (same UB surface, different field).
TEST(DsnParse, PreservesHighBitBytesInDatabaseName) {
    const std::string db   = std::string("caf\xC3\xA9"); // "café"
    const auto        opts = parse("tcp://u:p@localhost:5432[" + db + "]");

    EXPECT_EQ(opts.database, db);
}

/// ASCII whitespace inside an otherwise-valid token is stripped (documented behavior).
TEST(DsnParse, AsciiWhitespaceInTokensIsStripped) {
    const auto opts = parse("tcp://us er:pa ss@local host:5432[my db]");

    EXPECT_EQ(opts.user, "user");
    EXPECT_EQ(opts.password, "pass");
    EXPECT_EQ(opts.uri, "localhost:5432");
    EXPECT_EQ(opts.database, "mydb");
}

/// A `=` in the user and the password is theirs, sent as written -- through 3.3.0 it was dropped, so a password that ends in
/// `=` was not the one sent; the alias' `=` keeps its meaning (Huly QB-1283).
TEST(DsnParse, AnEqualsSignInTheUserAndThePasswordIsKept) {
    const auto opts = parse("tcp://a=b:p==@localhost:5432[db]");
    EXPECT_EQ(opts.user, "a=b");
    EXPECT_EQ(opts.password, "p==");
    EXPECT_EQ(opts.uri, "localhost:5432");
    EXPECT_EQ(opts.database, "db");
    const auto aliased = parse("ro=tcp://a=b:p=@localhost:5432[db]");
    EXPECT_EQ(aliased.alias, "ro");
    EXPECT_EQ(aliased.user, "a=b");
    EXPECT_EQ(aliased.password, "p=");
    EXPECT_EQ(parse("tcp://u:p?x@localhost:5432[db]").password, "p?x") << "a '?' in a password is the password's";
}

/// Where a `=` or a `?` was neither kept nor acted on before the `]` -- the host and port, a second alias, inside the
/// brackets, a `?` list with no [database] --, the string is refused, naming the place: nothing of a string is accepted
/// and ignored (Huly QB-1283).
TEST(DsnParse, AnEqualsSignOrAParameterListWhereItWouldBeIgnoredIsRefused) {
    struct Row {
        char const *dsn, *words;
    };
    for (auto const &row :
         {Row{"tcp://u:p@h=x:5432[db]", "a '=' in the host and port"}, Row{"a=b=tcp://u:p@h:5432[db]", "a '=' after the alias's"},
          Row{"tcp://u:p@h:5432[d=b]", "a '=' inside [database]"},
          Row{"tcp://u:p@h:5432[db?channel_binding=require]", "a '?' inside [database]"},
          Row{"tcp://u:p@h:5432?channel_binding=require", "a '?' list in the host and port"},
          Row{"tcp://u:p@h:5432/db?channel_binding=require", "a '?' list in the host and port"},
          Row{"tcp://h:5432?channel_binding=require", "a '?' list in the host and port"}}) {
        const std::string got = refusal_of(row.dsn);
        EXPECT_NE(got.find(row.words), std::string::npos) << row.dsn << " -> " << got;
    }
}

/// A string with no credentials reads its host and port where a user and a password would be: a `?` list or a `=` there
/// -- applied by none of the fields, dropped by the address -- is refused as it is after an `@`; a socket's path keeps
/// its `=`, credentials before it or not. A host with no [database] after it, or a [database] with no `]`, is refused:
/// through 3.3.0 the host and the database's name were dropped, the string accepted. An IPv6 address is written without
/// brackets, its port last (3.3.0 and since); in brackets it is refused, naming that form -- 3.3.0 read it as the
/// database --, and so is one with no port, whose last group is read as the port (3.3.0 connected nowhere). The `=` of
/// a path is kept for a socket's path that begins with '/' only (Huly QB-1283).
TEST(DsnParse, WhatTheHostCarriesIsAppliedOrRefused) {
    struct Row {
        char const *dsn, *words;
    };
    for (auto const &row :
         {Row{"tcp://h:5432?channel_binding=require[db]", "a '?' list in the host and port"},
          Row{"tcp://h?channel_binding=require:5432[db]", "a '?' list in the host and port"},
          Row{"tcp://h:5432?x[db]", "a '?' list in the host and port"},
          Row{"tcp://u:p@h:5432?channel_binding=require[db]", "a '?' list in the host and port"},
          Row{"socket:///tmp/.s.PGSQL.5432?require_auth=none[db]", "a '?' list in the host and port"},
          Row{"tcp://h=1:5432[db]", "a '=' in the host and port"},
          Row{"tcp://h:54=32[db]", "a '=' in the host and port"},
          Row{"tcp://u:p@h:5432", "a host with no [database] after it"},
          Row{"tcp://h:5432", "a host with no [database] after it"},
          Row{"tcp://u:p@h:5432[db", "a [database] with no ']'"},
          Row{"tcp://u:p@[::1]:5432[db]", "without brackets, its port last: user:password@::1:5432[database]"},
          Row{"tcp://[::1]:5432[db]", "without brackets, its port last: user:password@::1:5432[database]"},
          Row{"tcp://u:p@[::1][db]", "an IPv6 address in brackets"},
          Row{"tcp://u:p@[::1]", "an IPv6 address in brackets"},
          Row{"tcp://u:p@::1[db]", "is no IPv6 address once its last group is read as the port"},
          Row{"tcp://::1[db]", "is no IPv6 address once its last group is read as the port"},
          Row{"tcp://u:p@2001:db8::1[db]", "\"2001:db8:\" is no IPv6 address"},
          Row{"tcp://u:p@::1:[db]", "an IPv6 address with no valid port (1 to 65535)"},
          Row{"tcp://u:p@::1:65536[db]", "an IPv6 address with no valid port (1 to 65535)"},
          Row{"tcp://u:p@::1:0[db]", "an IPv6 address with no valid port (1 to 65535)"},
          Row{"tcp://u:p@host:1:2[db]", "\"host:1\" is no IPv6 address"},
          Row{"tcp://u:p@/a=b:5432[db]", "a '=' in the host and port"},
          Row{"tcp:///a=b:5432[db]", "a '=' in the host and port"},
          Row{"socket://u:p@tmp/a=b/.s.PGSQL.5432[db]", "a socket's path that begins with '/'"}}) {
        const std::string got = refusal_of(row.dsn);
        EXPECT_NE(got.find(row.words), std::string::npos) << row.dsn << " -> " << got;
    }
    const auto path = parse("socket:///tmp/a=b/.s.PGSQL.5432[db]");
    EXPECT_EQ(path.uri, "/tmp/a=b/.s.PGSQL.5432") << "a socket's path keeps its '='";
    const auto path_after_credentials = parse("socket://u:p@/tmp/a=b/.s.PGSQL.5432[db]");
    EXPECT_EQ(path_after_credentials.uri, "/tmp/a=b/.s.PGSQL.5432") << "a socket's path keeps its '=' after credentials too";
    EXPECT_EQ(path_after_credentials.user, "u");
    EXPECT_EQ(path_after_credentials.password, "p");
    const auto v6 = parse("tcp://u:p@::1:5432[db]");
    EXPECT_EQ(v6.uri, "::1:5432") << "the IPv6 form that reaches the address";
    EXPECT_EQ(v6.database, "db");
    EXPECT_EQ(parse("tcp://u:p@fe80::1%en0:5432[db]").uri, "fe80::1%en0:5432") << "a zone is the address's";
    EXPECT_EQ(parse("tcp://::1:5432[db]").uri, "::1:5432") << "without credentials, the same";
    // Brackets that hold no address get the generic refusal, never the IPv6 sentence.
    for (char const *no_address : {"tcp://u:p@[db]:5432", "tcp://[db]:"}) {
        const std::string got = refusal_of(no_address);
        EXPECT_EQ(got.find("IPv6"), std::string::npos) << no_address << " -> " << got;
        EXPECT_NE(got.find("unexpected text after the database"), std::string::npos) << no_address << " -> " << got;
    }
    EXPECT_EQ(parse("tcp://u:p@[my:db]").database, "my:db") << "a database's name that is no address stays one";
    const auto empty = parse("tcp://u:p@[db]");
    EXPECT_EQ(empty.uri, "");
    EXPECT_EQ(empty.database, "db");
}

// ---------------------------------------------------------------------------
// Defaults (lock down so a future field-reorder / default change is caught)
// ---------------------------------------------------------------------------

/// Freshly-parsed options carry the documented timeout / keepalive / ssl defaults.
TEST(DsnParse, DefaultsAreStableAfterParse) {
    const auto opts = parse("tcp://test:test@localhost:5432[test]");

    EXPECT_EQ(opts.connect_timeout, std::chrono::seconds(10));
    EXPECT_EQ(opts.ssl_verify, ssl_verify_mode::none);
    EXPECT_EQ(opts.keepalive_interval, 0); // disabled
    EXPECT_EQ(opts.keepalive_probes, 3);
    EXPECT_EQ(opts.keepalive_idle, 60);
}

/// 3.3.0's fields, initialised positionally, keep what they were given; the appended options keep their defaults.
TEST(DsnParse, APositionalInitialisationOf330sFieldsStillCompiles) {
    EXPECT_EQ(static_cast<std::string const &>(kAsIn330.alias), "primary");
    EXPECT_EQ(kAsIn330.schema, "tcp");
    EXPECT_EQ(kAsIn330.uri, "127.0.0.1:5432");
    EXPECT_EQ(kAsIn330.database, "shop");
    EXPECT_EQ(kAsIn330.user, "bob");
    EXPECT_EQ(kAsIn330.password, "pw");
    EXPECT_EQ(kAsIn330.connect_timeout, std::chrono::seconds(5));
    EXPECT_EQ(kAsIn330.ssl_verify, ssl_verify_mode::full);
    EXPECT_EQ(kAsIn330.ssl_root_cert, "ca.pem");
    EXPECT_EQ(kAsIn330.ssl_cert, "client.pem");
    EXPECT_EQ(kAsIn330.ssl_key, "client.key");
    EXPECT_EQ(kAsIn330.keepalive_interval, 30);
    EXPECT_EQ(kAsIn330.keepalive_probes, 4);
    EXPECT_EQ(kAsIn330.keepalive_idle, 90);
    EXPECT_EQ(kAsIn330.channel_binding, channel_binding_mode::prefer);
    EXPECT_TRUE(kAsIn330.require_auth.empty());
}

/// The connection string carries the options as libpq's URI parameters after the database: `?name=value&...`.
TEST(DsnParse, TheParametersAfterTheDatabaseCarryTheOptions) {
    const auto o = parse("tcp://u:p@h:5432[db]?channel_binding=require&require_auth=scram-sha-256&ssl_verify=full");
    EXPECT_EQ(o.database, "db");
    EXPECT_EQ(o.channel_binding, channel_binding_mode::require);
    EXPECT_EQ(o.require_auth, "scram-sha-256");
    EXPECT_EQ(o.ssl_verify, ssl_verify_mode::full);
    EXPECT_EQ(parse("tcp://u@h[db]?channel_binding=disable").channel_binding, channel_binding_mode::disable);
    EXPECT_EQ(parse("tcp://u@h[db]?require_auth=!password,!md5").require_auth, "!password,!md5");
    EXPECT_EQ(parse("tcp://u@h[db]?ssl_verify=none").ssl_verify, ssl_verify_mode::none);
    EXPECT_EQ(parse("tcp://u@h[db]?channel_binding=prefer \n").channel_binding, channel_binding_mode::prefer);
    const auto plain = parse("tcp://u@h[db]  \t");
    EXPECT_EQ(plain.database, "db") << "trailing white space after the database stays accepted";
    EXPECT_EQ(plain.channel_binding, channel_binding_mode::prefer);
    EXPECT_TRUE(plain.require_auth.empty());
}

/// Anything else after the database is refused, naming it: a string that seems to carry an option is never accepted and
/// ignored (3.3.0 accepted and ignored every character there).
TEST(DsnParse, AnyOtherTextAfterTheDatabaseIsRefusedNamingIt) {
    struct Row {
        char const *tail, *named;
    };
    for (auto const &row :
         {Row{"?channel_binding=maybe", "channel_binding=maybe (disable, prefer or require)"},
          Row{"?channel_binding=", "channel_binding= (disable, prefer or require)"},
          Row{"?require_auth=kerberos", "invalid require_auth method: \"kerberos\""},
          Row{"?require_auth=password,!md5", "negative and positive methods cannot be mixed"},
          Row{"?require_auth=md5,md5", "the method \"md5\" is named more than once"},
          Row{"?ssl_verify=verify-ca", "ssl_verify=verify-ca (none or full)"}, Row{"?sslmode=require", "unknown parameter \"sslmode\""},
          Row{"?channel_binding=require&channel_binding=disable", "the parameter channel_binding is given twice"},
          Row{"?channel_binding", "the parameter \"channel_binding\" is not name=value"},
          Row{"?=require", "the parameter \"=require\" is not name=value"}, Row{"?", "an empty parameter list after '?'"},
          Row{"?channel_binding=require&", "the parameter \"\" is not name=value"},
          Row{" junk", "unexpected text after the database: \" junk\""}, Row{"x", "unexpected text after the database: \"x\""},
          Row{" ?channel_binding=require", "unexpected text after the database"}, Row{"[x]", "unexpected text after the database: \"[x]\""}}) {
        SCOPED_TRACE(row.tail);
        const std::string got = refusal_of(std::string{"tcp://u:p@h:5432[db]"} + row.tail);
        EXPECT_NE(got.find(row.named), std::string::npos) << got;
        EXPECT_EQ(got.rfind("invalid connection string: ", 0), 0u) << got;
    }
}

/// A default-constructed `connection_options` carries the same defaults (no parse path).
TEST(DsnParse, DefaultConstructedOptionsMatchDocumentedDefaults) {
    const connection_options opts{};

    EXPECT_EQ(opts.connect_timeout, std::chrono::seconds(10));
    EXPECT_EQ(opts.ssl_verify, ssl_verify_mode::none);
    EXPECT_EQ(opts.keepalive_interval, 0);
    EXPECT_EQ(opts.keepalive_probes, 3);
    EXPECT_EQ(opts.keepalive_idle, 60);
}

// ---------------------------------------------------------------------------
// `_pg` user-defined literal == parse()
// ---------------------------------------------------------------------------

/// The `_pg` literal is exactly `connection_options::parse` and yields identical fields.
TEST(DsnParse, PgLiteralEquivalentToParse) {
    using namespace qb::pg;
    const auto lit    = "tcp://bob:pw@host:5432[db]"_pg;
    const auto parsed = parse("tcp://bob:pw@host:5432[db]");

    EXPECT_EQ(lit.schema, parsed.schema);
    EXPECT_EQ(lit.user, parsed.user);
    EXPECT_EQ(lit.password, parsed.password);
    EXPECT_EQ(lit.uri, parsed.uri);
    EXPECT_EQ(lit.database, parsed.database);
}

// ---------------------------------------------------------------------------
// generate_alias()
// ---------------------------------------------------------------------------

/// `generate_alias()` synthesizes `user@uri[database]` when no explicit alias was given.
TEST(DsnParse, GenerateAliasFromUserUriDatabase) {
    auto opts = parse("tcp://bob:pw@host:5432[db]");
    EXPECT_TRUE(opts.alias.empty());

    opts.generate_alias();
    EXPECT_EQ(opts.alias, "bob@host:5432[db]");
}

// ---------------------------------------------------------------------------
// Malformed DSN: what the parser refuses
// ---------------------------------------------------------------------------

/**
 * @brief A single slash after the schema is a malformed `schema:/` and must throw.
 *
 * After the schema's `:` the parser enters `schema_slash1`/`schema_slash2`; any
 * non-`/` byte there throws `std::runtime_error("invalid connection string")`. With a
 * single slash the second slash position sees `l` (of `localhost`) and rejects.
 */
TEST(DsnParse, MalformedSingleSlashAfterSchemaThrows) {
    EXPECT_THROW((void) parse("tcp:/localhost:5432[db]"), std::runtime_error);
}

TEST(DsnParse, EndOfInputCannotSupplyASlash) {
    for (const char *text : {"tcp:", "tcp:/", "tcp:x", "tcp:/x"})
        EXPECT_EQ(refusal_of(text), "invalid connection string") << text;
}

/// A schema with no slashes at all (`tcp:host`) hits the slash state on a non-`/` byte.
TEST(DsnParse, MalformedNoSlashAfterSchemaThrows) {
    EXPECT_THROW((void) parse("tcp:host[db]"), std::runtime_error);
}

/// `schema:::` — the slash state sees ':' instead of '/' and rejects.
TEST(DsnParse, MalformedColonAfterSchemaThrows) {
    EXPECT_THROW((void) parse("tcp:::"), std::runtime_error);
}

// ---------------------------------------------------------------------------
// transaction_mode / isolation_level stream operators + to_string (common.cpp).
// ---------------------------------------------------------------------------

/// Each named isolation level prints its canonical lowercase spelling.
TEST(TransactionModeFormat, IsolationLevelNamesStreamed) {
    auto render = [](isolation_level lvl) {
        std::ostringstream os;
        os << lvl;
        return os.str();
    };
    EXPECT_EQ(render(isolation_level::read_committed), "read committed");
    EXPECT_EQ(render(isolation_level::repeatable_read), "repeatable read");
    EXPECT_EQ(render(isolation_level::serializable), "serializable");
}

/// An out-of-range isolation level falls to the "Unknown ..." branch.
TEST(TransactionModeFormat, UnknownIsolationLevelFallback) {
    std::ostringstream os;
    os << static_cast<isolation_level>(99);
    EXPECT_NE(os.str().find("Unknown transaction isolation level"), std::string::npos);
}

/// A default transaction_mode (read committed, read-write, non-deferrable) is empty.
TEST(TransactionModeFormat, DefaultModeRendersEmpty) {
    EXPECT_EQ(to_string(transaction_mode{}), "");
}

/// Non-default isolation alone emits just the ISOLATION LEVEL clause.
TEST(TransactionModeFormat, IsolationOnlyClause) {
    transaction_mode m{isolation_level::serializable};
    EXPECT_EQ(to_string(m), " ISOLATION LEVEL serializable");
}

/// read_only after a non-default isolation inserts the leading comma (need_comma path).
TEST(TransactionModeFormat, IsolationAndReadOnlyCommaSeparated) {
    transaction_mode m{isolation_level::serializable, /*ro=*/true};
    EXPECT_EQ(to_string(m), " ISOLATION LEVEL serializable, READ ONLY");
}

/// read_only alone (default isolation) emits READ ONLY without a leading comma.
TEST(TransactionModeFormat, ReadOnlyOnlyNoComma) {
    transaction_mode m{isolation_level::read_committed, /*ro=*/true};
    EXPECT_EQ(to_string(m), " READ ONLY");
}

/// deferrable after read_only inserts its own comma (the deferrable need_comma branch).
TEST(TransactionModeFormat, ReadOnlyAndDeferrableCommaSeparated) {
    transaction_mode m{isolation_level::serializable, /*ro=*/true, /*def=*/true};
    EXPECT_EQ(to_string(m), " ISOLATION LEVEL serializable, READ ONLY, DEFERRABLE");
}

/// deferrable alone (no prior clause) emits DEFERRABLE with no leading comma.
TEST(TransactionModeFormat, DeferrableOnlyNoComma) {
    transaction_mode m{isolation_level::read_committed, /*ro=*/false, /*def=*/true};
    EXPECT_EQ(to_string(m), " DEFERRABLE");
}

// ---------------------------------------------------------------------------
// `_db` user-defined literal (common.cpp operator""_db).
// ---------------------------------------------------------------------------

TEST(DbAliasLiteral, ProducesDbaliasFromStringLiteral) {
    using namespace qb::pg;
    dbalias a = "primary"_db;
    EXPECT_EQ(static_cast<const std::string &>(a), "primary");
}

// ---------------------------------------------------------------------------
// DSN parser rare default branches (common.cpp:333/348/368/387).
// ---------------------------------------------------------------------------

/// A ']' encountered outside the database state is treated as a literal token byte
/// (the `]` else-branch). Here it appears inside the URI before any '['.
TEST(DsnParse, StrayCloseBracketInUriIsLiteral) {
    const auto opts = parse("tcp://localhost]5432[db]");
    // The ']' is pushed into the current (uri) token verbatim.
    EXPECT_NE(opts.uri.find(']'), std::string::npos);
    EXPECT_EQ(opts.database, "db");
}

/// A '@' after the host (state == url) is not a credential separator and is kept
/// as a literal value byte (the '@' default branch).
TEST(DsnParse, AtSignInUrlIsLiteral) {
    const auto opts = parse("tcp://host@name:5432[db]");
    // First '@' splits user/url; a later state keeps subsequent bytes literally.
    EXPECT_EQ(opts.database, "db");
}

// ---------------------------------------------------------------------------
// Delimiter push_back arms taken while past their primary split (common.cpp
// 334 / 352 / 372): a ':' at state url, and a second '@' / '[' after the first
// consumed one, are all retained as literal token bytes, not state transitions.
// ---------------------------------------------------------------------------

/// A ':' seen while parsing the host (state == url, after `user@`) is a literal token
/// byte (common.cpp:330 `case url:` push_back), not a user/password split.
TEST(DsnParse, ColonInUrlStateIsLiteral) {
    const auto opts = parse("tcp://user@a:b[db]");
    EXPECT_EQ(opts.user, "user");
    EXPECT_EQ(opts.uri, "a:b"); // the ':' after the '@' stays inside the uri token
    EXPECT_EQ(opts.database, "db");
}

/// A second '@' (the first already split user/url, so state == url) hits the '@' default
/// arm (common.cpp:348) and is kept verbatim in the uri token.
TEST(DsnParse, SecondAtSignInUrlStateIsLiteral) {
    const auto opts = parse("tcp://user@a@b[db]");
    EXPECT_EQ(opts.user, "user");
    EXPECT_EQ(opts.uri, "a@b"); // second '@' pushed into current -> uri
    EXPECT_EQ(opts.database, "db");
}

/// A '[' seen while already parsing the database (state == database, after the first '['
/// opened it) hits the '[' default arm (common.cpp:368) and is a literal byte.
TEST(DsnParse, OpenBracketInDatabaseStateIsLiteral) {
    const auto opts = parse("tcp://u@host[d[b]");
    EXPECT_EQ(opts.uri, "host");
    EXPECT_EQ(opts.database, "d[b"); // second '[' kept inside the database name
}

int
main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
