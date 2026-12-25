/**
 * @file unit/misc/module-surface.cpp
 * @brief Unit tests for small module-surface entry points that are otherwise uncovered:
 *        qb::pg::init(), the client_error exception-wrapping ctor, the SQLSTATE
 *        unknown-code sentinel, and the unconnected-database accessors.
 *
 * Pure logic, daemon-free, parallel-safe: no qb::Main, no event loop, no RESOURCE_LOCK.
 * Each case pins behavior confirmed directly in the module sources (pgsql.cpp, error.cpp,
 * sqlstates.cpp, pgsql.h).
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <memory>
#include <stdexcept>
#include <string>
#include <gtest/gtest.h>
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"

using namespace qb::pg;

// qb::pg::init() is defined in pgsql.cpp but has no public header declaration; forward
// declare it here to exercise the symbol. It performs the one-time module setup
// (detail::initialize_field_reader()).
namespace qb::pg {
void init();
}

// ---------------------------------------------------------------------------
// What a program written for 3.3.0 may declare in a class of its own on the module's classes: none of these names was the
// module's. A virtual function of the module with the same name and parameters refuses the class (another return type), or
// is overridden by its member with no diagnostic (the same one). They compile here, and none is called in the module's
// place: AMemberOfTheProgramsClassIsNeverTheLibrarysHook (startup-error.cpp) runs them (Huly QB-1283).
// ---------------------------------------------------------------------------
namespace module_surface_test {
struct answer {};

template <typename Base>
struct program_class : Base {
    using Base::Base;
    using node = qb::pg::detail::Transaction;

    answer failed_() noexcept;
    answer recovers_() const noexcept;
    answer await_frames_() noexcept;
    answer connection_ready_() const noexcept;
    answer sessions_ended_() const noexcept;
    answer sessions_begun_() const noexcept;
    answer block_ends_() const noexcept;
    answer failed_block() const noexcept;
    answer closer() const noexcept;
    answer keep(std::unique_ptr<node>) noexcept;
    answer kept() const noexcept;
    answer refusal_observer_() noexcept;
    answer keep_found_cause_(error::db_error const &) noexcept;
    answer found_cause_() const noexcept;
    answer forget_found_cause_() noexcept;
    answer failed_in_call_() const noexcept;
    answer in_failed_transaction() const noexcept;
    answer last_transaction_failed() const noexcept;
    answer at_its_turn_(bool);
    answer on_block_begin_() noexcept;
    answer note_block_begin_(int) noexcept;
    answer block_begin_queued() const noexcept;
    answer block_owned() const noexcept;
    answer calling_back() const noexcept;
    answer refuses_await() const noexcept;
};
static_assert(sizeof(program_class<qb::pg::tcp::database>) == sizeof(qb::pg::tcp::database));
static_assert(sizeof(program_class<qb::pg::transaction>) == sizeof(qb::pg::transaction));

struct program_query : qb::pg::detail::ISqlQuery {
    answer prepared_statement() const noexcept;
};
static_assert(sizeof(program_query) == sizeof(qb::pg::detail::ISqlQuery));

struct program_observer : qb::pg::detail::drained_query_observer {
    answer on_drained_node() noexcept;
};
static_assert(sizeof(program_observer) == sizeof(qb::pg::detail::drained_query_observer));
} // namespace module_surface_test

// ---------------------------------------------------------------------------
// qb::pg::init() initializes the module field reader.
// ---------------------------------------------------------------------------

/// init() runs the one-time module setup (field-reader initialization) with no daemon and
/// must not throw. It is idempotent, so a unit test can call it directly.
TEST(ModuleSurface, InitRunsWithoutThrowing) {
    EXPECT_NO_THROW(qb::pg::init());
}

// ---------------------------------------------------------------------------
// error::client_error wrapping an existing exception (error.cpp:165)
// ---------------------------------------------------------------------------

/// The exception-wrapping ctor prefixes the wrapped message with "Client thrown exception: "
/// and carries the synthetic client SQLSTATE "00000".
TEST(ModuleSurface, ClientErrorWrapsExceptionMessage) {
    const std::runtime_error  original("boom");
    const error::client_error wrapped(original);

    const std::string what = wrapped.what();
    EXPECT_NE(what.find("Client thrown exception: "), std::string::npos);
    EXPECT_NE(what.find("boom"), std::string::npos);
    EXPECT_EQ(wrapped.code, "00000");
}

// ---------------------------------------------------------------------------
// An error a program makes at namespace scope may be made before the module's own
// objects are: its SQLSTATE is read from a constant. Read from a map of the module's,
// it was unknown -- the map not made yet --, or its reading ended the process.
// ---------------------------------------------------------------------------
namespace module_surface_test {
error::client_error const made_at_namespace_scope{"made as the program loads"};
error::query_error const  another{"duplicate key", "ERROR", "23505", ""};
} // namespace module_surface_test

TEST(ModuleSurface, AnErrorMadeAtNamespaceScopeHasItsSqlstate) {
    EXPECT_EQ(module_surface_test::made_at_namespace_scope.sqlstate, sqlstate::successful_completion);
    EXPECT_EQ(module_surface_test::another.sqlstate, sqlstate::unique_violation);
    EXPECT_STREQ(module_surface_test::another.what(), "duplicate key");
}

// ---------------------------------------------------------------------------
// qb::pg::sqlstate::code_to_state returns unknown_code for an unknown code.
// ---------------------------------------------------------------------------

/// An unrecognized 5-char SQLSTATE maps to the unknown_code sentinel; a real code resolves
/// to a different (non-sentinel) enumerator.
TEST(ModuleSurface, UnknownSqlstateMapsToUnknownCode) {
    EXPECT_EQ(sqlstate::code_to_state("ZZZZZ"), sqlstate::unknown_code);
    EXPECT_NE(sqlstate::code_to_state("00000"), sqlstate::unknown_code); // successful_completion
    EXPECT_EQ(sqlstate::code_to_state(""), sqlstate::unknown_code);
    EXPECT_EQ(sqlstate::code_to_state("2350"), sqlstate::unknown_code);
    EXPECT_EQ(sqlstate::code_to_state("XX003"), sqlstate::unknown_code); // past the last text
}

// ---------------------------------------------------------------------------
// Unconnected tcp::database accessors (pgsql.h) — safe, well-defined defaults.
// Mirrors PgsqlCancel.ReturnsFalseWhenNotConnected in unit/auth/scram-and-cancel.cpp.
// ---------------------------------------------------------------------------

/// A fresh, never-connected database reports a zeroed server identity and no parameters.
TEST(ModuleSurface, UnconnectedDatabaseAccessorsReturnDefaults) {
    qb::pg::tcp::database db;
    EXPECT_EQ(db.server_version(), 0);
    EXPECT_EQ(db.backend_pid(), 0);
    EXPECT_FALSE(db.parameter_status("server_version").has_value());
}

// ---------------------------------------------------------------------------
// The reconnect contract's starting point, and the notification layout (Huly QB-111)
// ---------------------------------------------------------------------------

/// A never-connected database is idle and NOT connected: is_connected() means ready. Until 3.3 it was the
/// io base's flag, true on a fresh handle that had never opened a socket.
TEST(ModuleSurface, UnconnectedDatabaseIsIdleAndNotConnected) {
    qb::pg::tcp::database db;
    EXPECT_FALSE(db.is_connected()) << "a database that never connected reported itself connected";
    EXPECT_EQ(db.state(), qb::io::connection_state::idle);
    EXPECT_FALSE(db.is_reconnecting());
    EXPECT_TRUE(db.listened_channels().empty());
}

namespace module_surface_test {

/// What qb::pg::notification is laid out as: the 3.2 fields, then `kind` and `gap` (additive growth).
struct notification_layout {
    int                       server_backend_pid;
    std::string               channel;
    std::string               payload;
    qb::pg::notification_kind kind;
    qb::io::gap_info          gap;
};

} // namespace module_surface_test

static_assert(sizeof(qb::pg::notification) == sizeof(module_surface_test::notification_layout),
              "qb::pg::notification grew beyond its 3.3 fields: record the ABI change in the CHANGELOG");

/// A notification is a NOTIFY unless it says otherwise; `gap` is meaningful only on a marker.
TEST(ModuleSurface, ANotificationIsANotifyByDefault) {
    const qb::pg::notification n;
    EXPECT_EQ(n.kind, qb::pg::notification_kind::notify);
    EXPECT_EQ(n.gap.lost, 0u);
}

int
main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
