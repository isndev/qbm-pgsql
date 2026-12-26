/**
 * @file unit/prepared/prepared-storage-lru.cpp
 * @brief Unit tests for the prepared-statement LRU storage + result name-cache.
 *
 * Daemon-free, parallel-safe (no `RESOURCE_LOCK`, no event loop). Extracted from the
 * four bare `TEST()`s in `test-prepared-statements.cpp`:
 *  - `PreparedStorageLRUTest.EvictionPolicy` — capacity, access-promotion, eviction count;
 *  - `PreparedStorageStressTest.HighVolumeEviction` — 1000 inserts / 100-slot cache;
 *  - `PreparedStorageStressTest.AccessPatternPromotion` — accessed entries survive;
 *  - copied/moved storage keeps its own LRU index, including self-move; const lookup promotes recency;
 *  - a shrink evicts down to the new bound; every named statement evicted is queued for a server-side
 *    `Close('S')`, carried by the Parse that evicted it or by the next Bind (Huly QB-207); hits and misses
 *    count named executions only;
 *  - `NameCacheTest.LazyInitialization` — REWRITTEN from a zero-assertion placeholder
 *    (`std::cout "placeholder"`) into a real check of `result_impl::column_index_of`'s
 *    lazy O(1) name-cache (built on first lookup; miss → npos).
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <gtest/gtest.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

namespace {
// The fault: once armed, let `allocations_to_pass` allocations through and fail the next one. A countdown, not
// "the next allocation", because the cache builds a std::string key before it touches its LRU list, and where a
// std::string allocates even when short -- MSVC's iterator debugging gives every string a container proxy -- that
// key, not the promotion, would absorb the fault. `key_allocations()` measures what the key costs in this build.
thread_local bool        fail_armed          = false;
thread_local std::size_t allocations_to_pass = 0;
thread_local bool        counting            = false;
thread_local std::size_t allocations_counted = 0;
} // namespace

// This test binary contains only the prepared-storage and name-cache unit tests.
// The fault is armed only around one cache call on the current thread. Every allocation of the program, whichever of
// the twenty forms makes it -- the aligned ones included --, is shown here first (qb's qb_test_global_allocation.h).
bool
qb::test::global_allocation::admit(std::size_t) noexcept {
    if (counting)
        ++allocations_counted;
    if (fail_armed) {
        if (allocations_to_pass == 0) {
            fail_armed = false;
            return false;
        }
        --allocations_to_pass;
    }
    return true;
}

using namespace qb::pg;
using namespace qb::pg::detail;

namespace {

/// Allocations a std::string copy of `name` costs in this build: 0 for a name the small-string buffer holds, 1
/// under MSVC's iterator debugging (the container proxy). PreparedStorage::get and ::push build such a key first.
[[nodiscard]] std::size_t
key_allocations(std::string_view name) {
    allocations_counted = 0;
    counting            = true;
    {
        std::string          key(name);
        volatile std::size_t sink = key.size();
        (void) sink;
    }
    counting = false;
    return allocations_counted;
}

/// Fail the first allocation after `pass` others, for the lifetime of this object.
struct FailNextAllocation {
    explicit FailNextAllocation(std::size_t pass) {
        allocations_to_pass = pass;
        fail_armed          = true;
    }
    ~FailNextAllocation() {
        fail_armed = false;
    }
};

/// Build a minimal PreparedQuery (name + SQL only; types/row-description empty).
[[nodiscard]] PreparedQuery
make_query(std::string name, std::string sql) {
    return PreparedQuery{std::move(name), std::move(sql), {}, {}};
}

/// Append a named result column (only `name` and `type_oid` matter for the name cache).
void
add_column(result_impl &r, std::string name, oid type_oid) {
    field_description fd{};
    fd.name        = std::move(name);
    fd.type_oid    = type_oid;
    fd.format_code = protocol_data_format::Text;
    r.row_description().push_back(std::move(fd));
}

} // namespace

// ---------------------------------------------------------------------------
// PreparedStorage — LRU eviction
// ---------------------------------------------------------------------------

/**
 * @brief LRU eviction respects access order, capacity, and the eviction counter.
 */
TEST(PreparedStorageLRU, EvictionPolicy) {
    PreparedStorage storage(3); // Max 3 entries.

    storage.push(make_query("q1", "SELECT 1"));
    storage.push(make_query("q2", "SELECT 2"));
    storage.push(make_query("q3", "SELECT 3"));

    EXPECT_EQ(storage.size(), 3u);
    EXPECT_EQ(storage.max_size(), 3u);
    EXPECT_TRUE(storage.has("q1"));
    EXPECT_TRUE(storage.has("q2"));
    EXPECT_TRUE(storage.has("q3"));
    EXPECT_EQ(storage.evicted_count(), 0u);

    // Touch q1 so it becomes most-recently-used; q2 is now the LRU victim.
    EXPECT_EQ(storage.get("q1").expression, "SELECT 1");

    // Insert q4 over capacity → evicts q2 (least recently used).
    storage.push(make_query("q4", "SELECT 4"));

    EXPECT_EQ(storage.size(), 3u);   // still at capacity
    EXPECT_TRUE(storage.has("q1"));  // accessed → survives
    EXPECT_FALSE(storage.has("q2")); // LRU → evicted
    EXPECT_TRUE(storage.has("q3"));
    EXPECT_TRUE(storage.has("q4")); // newly inserted
    EXPECT_EQ(storage.evicted_count(), 1u);

    // Grow capacity: a further insert no longer evicts.
    storage.set_max_size(5);
    EXPECT_EQ(storage.max_size(), 5u);
    storage.push(make_query("q5", "SELECT 5"));
    EXPECT_EQ(storage.size(), 4u);
    EXPECT_EQ(storage.evicted_count(), 1u); // unchanged
    EXPECT_TRUE(storage.has("q5"));
}

/// The stored value is the exact query that was pushed (push returns/keeps it intact).
TEST(PreparedStorageLRU, PushReturnsStoredQueryAndGetReadsItBack) {
    PreparedStorage storage(2);
    const auto     &stored = storage.push(make_query("named", "SELECT name FROM t"));

    EXPECT_EQ(stored.name, "named");
    EXPECT_EQ(stored.expression, "SELECT name FROM t");
    EXPECT_EQ(storage.get("named").expression, "SELECT name FROM t");
}

/// `get()` on an absent name throws (documented `std::out_of_range`).
TEST(PreparedStorageLRU, GetMissingThrows) {
    PreparedStorage storage(2);
    storage.push(make_query("present", "SELECT 1"));
    EXPECT_FALSE(storage.has("absent"));
    EXPECT_THROW((void) storage.get("absent"), std::out_of_range);
}

// ---------------------------------------------------------------------------
// PreparedStorage — stress
// ---------------------------------------------------------------------------

/**
 * @brief 1000 inserts into a 100-slot cache: size capped, 900 evicted, last 100 kept.
 */
TEST(PreparedStorageStress, HighVolumeEviction) {
    constexpr size_t CACHE_SIZE  = 100;
    constexpr size_t NUM_QUERIES = 1000;

    PreparedStorage storage(CACHE_SIZE);

    for (size_t i = 0; i < NUM_QUERIES; ++i) {
        storage.push(make_query("query_" + std::to_string(i), "SELECT " + std::to_string(i)));
        ASSERT_LE(storage.size(), CACHE_SIZE); // never exceeds capacity
    }

    EXPECT_EQ(storage.size(), CACHE_SIZE);
    EXPECT_EQ(storage.evicted_count(), NUM_QUERIES - CACHE_SIZE);

    // Exactly the final 100 (query_900..query_999) remain.
    for (size_t i = 0; i < NUM_QUERIES; ++i) {
        const std::string name = "query_" + std::to_string(i);
        if (i >= NUM_QUERIES - CACHE_SIZE)
            EXPECT_TRUE(storage.has(name)) << name << " should be retained";
        else
            EXPECT_FALSE(storage.has(name)) << name << " should be evicted";
    }
}

/**
 * @brief Accessed entries are promoted and survive; never-accessed entries are evicted.
 */
TEST(PreparedStorageStress, AccessPatternPromotion) {
    PreparedStorage storage(5);

    for (int i = 0; i < 5; ++i)
        storage.push(make_query("q" + std::to_string(i), "SELECT " + std::to_string(i)));

    // Promote q0, q1, q2 to most-recently-used.
    EXPECT_EQ(storage.get("q0").expression, "SELECT 0");
    EXPECT_EQ(storage.get("q1").expression, "SELECT 1");
    EXPECT_EQ(storage.get("q2").expression, "SELECT 2");

    // Two inserts over capacity evict the two never-touched entries (q3, q4).
    storage.push(make_query("q5", "SELECT 5"));
    storage.push(make_query("q6", "SELECT 6"));

    EXPECT_TRUE(storage.has("q0"));
    EXPECT_TRUE(storage.has("q1"));
    EXPECT_TRUE(storage.has("q2"));
    EXPECT_FALSE(storage.has("q3"));
    EXPECT_FALSE(storage.has("q4"));
    EXPECT_TRUE(storage.has("q5"));
    EXPECT_TRUE(storage.has("q6"));
    EXPECT_EQ(storage.evicted_count(), 2u);
}

/// A shrink evicts down to the new bound. It used to apply the pre-insertion rule (make room for
/// one more) and leave the cache one entry below the capacity it had just been given.
TEST(PreparedStorageLRU, SetMaxSizeShrinksToTheNewBoundExactly) {
    PreparedStorage storage(5);
    for (int i = 0; i < 5; ++i)
        storage.push(make_query("q" + std::to_string(i), "SELECT " + std::to_string(i)));

    storage.set_max_size(3);
    EXPECT_EQ(storage.max_size(), 3u);
    EXPECT_EQ(storage.size(), 3u);
    EXPECT_EQ(storage.evicted_count(), 2u);
    EXPECT_FALSE(storage.has("q0"));
    EXPECT_FALSE(storage.has("q1"));
    EXPECT_TRUE(storage.has("q2"));
    EXPECT_TRUE(storage.has("q4"));
}

/**
 * @brief Every named statement the LRU evicts is queued for a server-side Close, once; the unnamed
 *        statement is evicted without one (the next unnamed Parse replaces it on the server).
 */
TEST(PreparedStorageLRU, EvictionQueuesTheServerCloseOfNamedStatementsOnly) {
    PreparedStorage storage(2);
    storage.push(make_query("a", "SELECT 1"));
    storage.push(make_query("", "SELECT $1::int"));
    EXPECT_FALSE(storage.has_pending_close());

    // A cached name needs no room, even in a full cache.
    storage.make_room_for("a");
    storage.make_room_for("");
    EXPECT_EQ(storage.size(), 2u);
    EXPECT_FALSE(storage.has_pending_close());

    // A new name in a full cache evicts the least recently used entry, "a", before its Parse.
    storage.make_room_for("b");
    EXPECT_FALSE(storage.has("a"));
    EXPECT_EQ(storage.size(), 1u);
    ASSERT_TRUE(storage.has_pending_close());
    EXPECT_EQ(storage.take_pending_close(), std::vector<std::string>{"a"});
    EXPECT_FALSE(storage.has_pending_close());
    storage.push(make_query("b", "SELECT 2")); // ParseComplete: the slot is free, nothing more goes
    EXPECT_EQ(storage.evicted_count(), 1u);

    // The unnamed statement is now the LRU: evicted, never queued for a Close.
    storage.make_room_for("c");
    EXPECT_FALSE(storage.has(""));
    EXPECT_FALSE(storage.has_pending_close());
    EXPECT_EQ(storage.evicted_count(), 2u);

    // A shrink queues every named statement it evicts, oldest first, and clear() (a new backend
    // session) drops the Closes owed to the old one.
    storage.push(make_query("c", "SELECT 3"));
    storage.set_max_size(1);
    EXPECT_EQ(storage.take_pending_close(), std::vector<std::string>{"b"});
    storage.set_max_size(3);
    storage.push(make_query("d", "SELECT 4"));
    storage.set_max_size(1);
    ASSERT_TRUE(storage.has_pending_close());
    storage.clear();
    EXPECT_FALSE(storage.has_pending_close());
    EXPECT_EQ(storage.size(), 0u);
}

/// Hits and misses count the named executions about to be sent; the unnamed slot is not counted.
TEST(PreparedStorageLRU, HitsAndMissesCountNamedExecutionsOnly) {
    PreparedStorage storage(2);
    storage.push(make_query("a", "SELECT 1"));
    storage.push(make_query("", "SELECT $1::int"));

    EXPECT_TRUE(storage.lookup_for_execute("a"));
    EXPECT_TRUE(storage.lookup_for_execute("a"));
    EXPECT_FALSE(storage.lookup_for_execute("never_prepared"));
    EXPECT_TRUE(storage.lookup_for_execute(""));
    EXPECT_EQ(storage.hits(), 2u);
    EXPECT_EQ(storage.misses(), 1u);

    // A miss caused by the LRU is a miss like any other.
    storage.push(make_query("b", "SELECT 2"));
    EXPECT_FALSE(storage.lookup_for_execute("a"));
    EXPECT_EQ(storage.misses(), 2u);

    // has() stays a pure query.
    EXPECT_TRUE(storage.has("b"));
    EXPECT_EQ(storage.hits(), 2u);
    EXPECT_EQ(storage.misses(), 2u);
}

/// Split a frontend byte stream into (tag, body) messages.
[[nodiscard]] static std::vector<std::pair<char, std::string>>
frontend_messages(message const &m) {
    const auto                                range = m.buffer();
    const std::string                         bytes(range.first, range.second);
    std::vector<std::pair<char, std::string>> out;
    std::size_t                               at = 0;
    while (at + 5 <= bytes.size()) {
        const auto octet = [&](std::size_t i) {
            return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i]));
        };
        const std::uint32_t len = (octet(at + 1) << 24) | (octet(at + 2) << 16) | (octet(at + 3) << 8) | octet(at + 4);
        if (len < 4 || at + 1 + len > bytes.size())
            break;
        out.emplace_back(bytes[at], bytes.substr(at + 5, len - 4));
        at += 1 + len;
    }
    EXPECT_EQ(at, bytes.size()) << "trailing bytes do not frame as messages";
    return out;
}

/**
 * @brief The Parse that evicts a statement carries that statement's Close('S') ahead of itself in
 *        the same message — no extra round trip — and the Bind after a shrink carries the Closes
 *        the shrink owed (Huly QB-207).
 */
TEST(PreparedStorageLRU, EvictingParseCarriesTheCloseInItsOwnMessage) {
    PreparedStorage storage(1);
    storage.push(make_query("old_stmt", "SELECT 1"));

    const PreparedQuery fresh{"new_stmt", "SELECT 2", {}, {}};
    ParseQuery          parse(storage, fresh, [] {}, [](error::db_error const &) {});
    const auto          parse_msgs = frontend_messages(parse.get());
    ASSERT_EQ(parse_msgs.size(), 4u);
    EXPECT_EQ(parse_msgs[0].first, 'C');
    EXPECT_EQ(parse_msgs[0].second, std::string("Sold_stmt\0", 10));
    EXPECT_EQ(parse_msgs[1].first, 'P');
    EXPECT_EQ(parse_msgs[2].first, 'D');
    EXPECT_EQ(parse_msgs[3].first, 'S');
    EXPECT_FALSE(storage.has("old_stmt"));
    EXPECT_FALSE(storage.has_pending_close());

    // ParseComplete, then a Parse with room to spare carries no Close.
    storage.push(PreparedQuery{fresh});
    storage.set_max_size(2);
    const PreparedQuery second{"second_stmt", "SELECT 3", {}, {}};
    ParseQuery          parse2(storage, second, [] {}, [](error::db_error const &) {});
    const auto          parse2_msgs = frontend_messages(parse2.get());
    ASSERT_EQ(parse2_msgs.size(), 3u);
    EXPECT_EQ(parse2_msgs[0].first, 'P');
    storage.push(PreparedQuery{second});

    // A shrink evicts at once; the next Bind carries the Close it owes, then Bind/Execute/Sync.
    storage.set_max_size(1);
    ASSERT_TRUE(storage.has("second_stmt"));
    ExecuteQuery bind(storage, "second_stmt", QueryParams{}, [] {}, [](error::db_error const &) {});
    ASSERT_TRUE(bind.is_valid());
    const auto bind_msgs = frontend_messages(bind.get());
    ASSERT_EQ(bind_msgs.size(), 4u);
    EXPECT_EQ(bind_msgs[0].first, 'C');
    EXPECT_EQ(bind_msgs[0].second, std::string("Snew_stmt\0", 10));
    EXPECT_EQ(bind_msgs[1].first, 'B');
    EXPECT_EQ(bind_msgs[2].first, 'E');
    EXPECT_EQ(bind_msgs[3].first, 'S');

    // The queue is drained: the next Bind is Bind/Execute/Sync alone.
    ExecuteQuery bind2(storage, "second_stmt", QueryParams{}, [] {}, [](error::db_error const &) {});
    ASSERT_TRUE(bind2.is_valid());
    EXPECT_EQ(frontend_messages(bind2.get()).size(), 3u);
}

/// What a prepared execution sends is one buffer, asked for once: neither the parameters nor the columns make it grow
/// (Huly QB-1326). A build whose library allocates by itself is compared with itself.
TEST(PreparedStorageLRU, TheMessageOfAnExecutionIsAskedForOnce) {
    PreparedStorage storage(4);
    PreparedQuery   wide = make_query("wide", "SELECT 1");
    for (int column = 0; column < 40; ++column)
        wide.row_description.push_back(field_description{});
    storage.push(make_query("bare", "SELECT 1"));
    storage.push(std::move(wide));

    const auto allocations = [&storage](std::string_view name, QueryParams &&params) {
        ExecuteQuery execution(storage, name, std::move(params), [] {}, [](error::db_error const &) {});
        allocations_counted = 0;
        counting            = true;
        const message sent  = execution.get();
        counting            = false;
        EXPECT_EQ(frontend_messages(sent).size(), 3u) << name;
        return allocations_counted;
    };
    const std::size_t bare = allocations("bare", QueryParams{});
    if (qb::test::global_allocation::replaced) {
        EXPECT_GT(bare, 0u);
    }
    EXPECT_EQ(allocations("bare", QueryParams{1, std::int64_t{2}, 3.0, std::string(3000, 'x'), true}), bare);
    EXPECT_EQ(allocations("wide", QueryParams{std::string(100, 'y')}), bare);
}

TEST(PreparedStorageLRU, CopyConstructionKeepsQueriesAndOrderIndependent) {
    PreparedStorage source(2);
    source.push(make_query("q1", "SELECT 1"));
    source.push(make_query("q2", "SELECT 2"));

    PreparedStorage copy(source);
    EXPECT_EQ(copy.get("q1").expression, "SELECT 1"); // promote only in copy
    source.push(make_query("q1", "SELECT 11"));
    EXPECT_EQ(copy.get("q1").expression, "SELECT 1");
    copy.push(make_query("q3", "SELECT 3"));
    EXPECT_FALSE(copy.has("q2"));
    EXPECT_TRUE(source.has("q2"));
    EXPECT_EQ(source.get("q1").expression, "SELECT 11");
}

TEST(PreparedStorageLRU, CopyAssignmentSurvivesSourceDestruction) {
    PreparedStorage copy(2);
    copy.push(make_query("old", "SELECT 9"));
    {
        PreparedStorage source(2);
        source.push(make_query("q1", "SELECT 1"));
        source.push(make_query("q2", "SELECT 2"));
        copy = source;
    }

    EXPECT_FALSE(copy.has("old"));
    EXPECT_EQ(copy.get("q1").expression, "SELECT 1");
    copy.push(make_query("q3", "SELECT 3"));
    EXPECT_FALSE(copy.has("q2"));
    EXPECT_TRUE(copy.has("q1"));
    const auto &alias = copy;
    copy              = alias;
    EXPECT_EQ(copy.get("q1").expression, "SELECT 1");
}

TEST(PreparedStorageLRU, ConstLookupPromotesRecency) {
    PreparedStorage source(2);
    source.push(make_query("q1", "SELECT 1"));
    source.push(make_query("q2", "SELECT 2"));
    const PreparedStorage storage(std::move(source));

    EXPECT_EQ(storage.get("q1").expression, "SELECT 1");
    PreparedStorage copy(storage);
    copy.push(make_query("q3", "SELECT 3"));
    EXPECT_TRUE(copy.has("q1"));
    EXPECT_FALSE(copy.has("q2"));
}

// The two cases below hold that a promotion allocates nothing by arming a fault it must not reach: the fault fails the
// allocation it names -- the first one, or the one after those it lets through --, whatever form makes it, or they
// would pass with a promotion that allocates.
TEST(PreparedStorageLRU, TheArmedFaultFailsTheAllocationItNames) {
    bool first = false;
    {
        FailNextAllocation fault(0);
        try {
            ::operator delete(::operator new(16));
        } catch (const std::bad_alloc &) {
            first = true;
        }
    }
    bool second = false;
    {
        FailNextAllocation fault(1);
        ::operator delete(::operator new(16)); // the one let through
        void *const refused = ::operator new[](16, std::nothrow);
        second              = refused == nullptr;
        ::operator delete[](refused);
    }
    EXPECT_TRUE(first) << "the first allocation armed to fail was made";
    EXPECT_TRUE(second) << "the allocation after the one let through, a nothrow one, was made";
}

TEST(PreparedStorageLRU, ConstLookupPromotionSurvivesAllocationFailure) {
    PreparedStorage source(2);
    source.push(make_query("a", "SELECT 1"));
    source.push(make_query("b", "SELECT 2"));
    const PreparedStorage &storage = source;

    bool threw = false;
    {
        FailNextAllocation fault(key_allocations("a")); // the key may allocate; the promotion must not
        try {
            (void) storage.get("a");
        } catch (const std::bad_alloc &) {
            threw = true;
        }
    }
    ASSERT_FALSE(threw);
    EXPECT_EQ(storage.size(), 2u);

    PreparedStorage copy(storage);
    copy.push(make_query("c", "SELECT 3"));
    EXPECT_TRUE(copy.has("a"));
    EXPECT_FALSE(copy.has("b"));
    EXPECT_TRUE(copy.has("c"));
}

TEST(PreparedStorageLRU, ExistingPushPromotionSurvivesAllocationFailure) {
    PreparedStorage storage(2);
    storage.push(make_query("a", "SELECT 1"));
    storage.push(make_query("b", "SELECT 2"));
    auto replacement = make_query("a", "SELECT 11");

    bool threw = false;
    {
        FailNextAllocation fault(key_allocations("a")); // the key may allocate; the promotion must not
        try {
            (void) storage.push(std::move(replacement));
        } catch (const std::bad_alloc &) {
            threw = true;
        }
    }
    ASSERT_FALSE(threw);
    EXPECT_EQ(storage.size(), 2u);
    EXPECT_EQ(storage.get("a").expression, "SELECT 11");

    storage.push(make_query("c", "SELECT 3"));
    EXPECT_TRUE(storage.has("a"));
    EXPECT_FALSE(storage.has("b"));
    EXPECT_TRUE(storage.has("c"));
}

TEST(PreparedStorageLRU, MoveConstructionAndAssignmentRetainOrder) {
    PreparedStorage source(2);
    source.push(make_query("q1", "SELECT 1"));
    source.push(make_query("q2", "SELECT 2"));
    PreparedStorage moved(std::move(source));
    source.clear();
    EXPECT_EQ(moved.get("q1").expression, "SELECT 1");
    moved.push(make_query("q3", "SELECT 3"));
    EXPECT_FALSE(moved.has("q2"));

    PreparedStorage assigned(1);
    assigned.push(make_query("old", "SELECT 9"));
    assigned = std::move(moved);
    if (moved.has("old")) {
        ASSERT_EQ(moved.size(), 1u);
        EXPECT_EQ(moved.get("old").expression, "SELECT 9");
    }
    moved.clear();
    EXPECT_EQ(assigned.max_size(), 2u);
    EXPECT_EQ(assigned.get("q1").expression, "SELECT 1");
    EXPECT_TRUE(assigned.has("q3"));
}

TEST(PreparedStorageLRU, SelfMoveKeepsIndexAndOrderUsable) {
    PreparedStorage storage(2);
    storage.push(make_query("q1", "SELECT 1"));
    storage.push(make_query("q2", "SELECT 2"));

    auto &same = storage;
    storage    = std::move(same);
    EXPECT_EQ(storage.size(), 2u);
    EXPECT_EQ(storage.get("q1").expression, "SELECT 1");

    PreparedStorage copy(storage);
    copy.push(make_query("q3", "SELECT 3"));
    EXPECT_TRUE(copy.has("q1"));
    EXPECT_FALSE(copy.has("q2"));

    storage.push(make_query("q3", "SELECT 3"));
    EXPECT_TRUE(storage.has("q1"));
    EXPECT_FALSE(storage.has("q2"));
}

// ---------------------------------------------------------------------------
// result_impl — lazy O(1) column name cache (rewritten from a no-assert placeholder)
// ---------------------------------------------------------------------------

/**
 * @brief `column_index_of` builds its name→index map lazily and returns npos on miss.
 *
 * The old `NameCacheTest.LazyInitialization` asserted nothing (a `std::cout` placeholder
 * deferred "to integration"). The cache is in fact pure-logic: `result_impl` holds a
 * `mutable` name map built on the first `column_index_of` call from the row description.
 * Here we populate the description directly, then verify every name resolves to its
 * 0-based position and an unknown name resolves to npos (`(usmallint)-1`).
 */
TEST(NameCache, LazyInitializationResolvesColumnsAndMisses) {
    result_impl r;
    add_column(r, "id", oid::int4);
    add_column(r, "name", oid::text);
    add_column(r, "created_at", oid::timestamptz);

    // First lookup triggers the lazy build; the index is the column's position.
    EXPECT_EQ(r.column_index_of("id"), 0u);
    EXPECT_EQ(r.column_index_of("name"), 1u);
    EXPECT_EQ(r.column_index_of("created_at"), 2u);

    // Unknown column → npos sentinel (static_cast<usmallint>(-1)).
    EXPECT_EQ(r.column_index_of("missing"), static_cast<usmallint>(-1));

    // Repeated lookups (cache already built) stay consistent.
    EXPECT_EQ(r.column_index_of("name"), 1u);
}

/// An empty result set has no columns: every lookup is a npos miss.
TEST(NameCache, EmptyDescriptionAlwaysMisses) {
    result_impl r;
    EXPECT_EQ(r.column_index_of("anything"), static_cast<usmallint>(-1));
}

int
main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
