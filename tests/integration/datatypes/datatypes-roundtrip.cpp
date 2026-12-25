/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file datatypes-roundtrip.cpp
 * @brief Integration: PostgreSQL data-type wire round-trips against a live backend.
 *
 * Each value is bound through the extended (prepared) protocol so result columns come
 * back in **binary** format — the path that exercises the module's `TypeConverter`
 * codecs (the simple-query path returns text and bypasses them). Every scalar carries a
 * server-side ground-truth check (`::text` cast / `= $1` round-trip) in addition to the
 * decoded C++ value, so a converter that silently agrees with itself cannot pass.
 *
 * Skips (never fails) when the daemon is unreachable, via the shared fixture.
 *
 * Migrated from test-data-types-integration.cpp. Key changes vs the monolith:
 *   - scalar skeleton parametrized via TYPED_TEST (kills ~600 LOC of copy-paste);
 *   - TIMESTAMP/TIMESTAMPTZ tolerance tightened 86400s -> 1s, pinned `SET TIME ZONE 'UTC'`
 *     + a fixed UTC instant (no `std::mktime`/`std::time(nullptr)` seed);
 *   - JSONB asserts the canonical decoded shape (no array-of-pairs self-normalize, no
 *     try/catch warning downgrade);
 *   - EdgeCases round-trips NUMERIC / DATE through real typed columns (not "HIGHPREC:" TEXT);
 *   - added: float NaN/±Inf, NUMERIC NaN/±Inf specials, DATE ±infinity sentinels,
 *     multi-dimensional + NULL-element arrays, empty-bytea-as-param protocol path.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <qb/io/async.h>
#include <qb/json.h>
#include <qb/uuid.h>
#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/test_config.hpp"
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"

using namespace qb::pg;
using qb::pg::detail::numeric; // exact-decimal marker type (lives in detail)
using qb::pg::test::PgIntegrationTest;

namespace {

/**
 * @brief Fixture: a connected `db_` plus a scratch table per test, dropped on teardown.
 *
 * Session TZ pinned to UTC so timestamp/timestamptz round-trips are deterministic.
 */
class DataTypesRoundTrip : public PgIntegrationTest {
protected:
    void
    SetUp() override {
        PgIntegrationTest::SetUp(); // connect-or-skip
        if (IsSkipped() || HasFatalFailure())
            return;
        ASSERT_TRUE(db_->execute("SET TIME ZONE 'UTC'", discard_query, discard_error).await());
    }
};

} // namespace

// ===========================================================================
// Scalar round-trips — parametrized over (C++ type, OID, value, server ground truth)
// ===========================================================================
//
// Each TypeParam binds the value as a typed parameter (binary), reads it back through a
// prepared SELECT (binary result), and ALSO asks the server to render it as text via a
// `::text` cast so the assertion is anchored to PostgreSQL's own output, not to a buffer
// the converter emitted itself.

namespace {

// expected_result_format(): the per-column result format the client requests in Bind. The
// framework opts INTO binary only for OIDs it has a verified binary decoder for (see
// common.h `type_oid_prefers_binary_result_format`); everything else degrades to TEXT. So a
// SMALLINT/INTEGER/BIGINT/BOOLEAN column comes back Binary, but a TEXT column comes back Text.
struct ScalarSmallint {
    using cpp_t = smallint;
    static cpp_t
    value() {
        return smallint{-12345};
    }
    static const char *
    col_type() {
        return "SMALLINT";
    }
    static const char *
    server_text() {
        return "-12345";
    }
    static protocol_data_format
    expected_result_format() {
        return protocol_data_format::Binary;
    }
};
struct ScalarInteger {
    using cpp_t = integer;
    static cpp_t
    value() {
        return integer{1234567890};
    }
    static const char *
    col_type() {
        return "INTEGER";
    }
    static const char *
    server_text() {
        return "1234567890";
    }
    static protocol_data_format
    expected_result_format() {
        return protocol_data_format::Binary;
    }
};
struct ScalarBigint {
    using cpp_t = bigint;
    static cpp_t
    value() {
        return std::numeric_limits<bigint>::max();
    }
    static const char *
    col_type() {
        return "BIGINT";
    }
    static const char *
    server_text() {
        return "9223372036854775807";
    }
    static protocol_data_format
    expected_result_format() {
        return protocol_data_format::Binary;
    }
};
struct ScalarBigintMin {
    using cpp_t = bigint;
    static cpp_t
    value() {
        return std::numeric_limits<bigint>::min();
    }
    static const char *
    col_type() {
        return "BIGINT";
    }
    static const char *
    server_text() {
        return "-9223372036854775808";
    }
    static protocol_data_format
    expected_result_format() {
        return protocol_data_format::Binary;
    }
};
struct ScalarBoolean {
    using cpp_t = bool;
    static cpp_t
    value() {
        return true;
    }
    static const char *
    col_type() {
        return "BOOLEAN";
    }
    static const char *
    server_text() {
        return "true";
    }
    static protocol_data_format
    expected_result_format() {
        return protocol_data_format::Binary;
    }
};
struct ScalarText {
    using cpp_t = std::string;
    static cpp_t
    value() {
        return std::string{"unicode: \xC3\xA9\xC3\xA8\xE2\x82\xAC"};
    } // éè€
    static const char *
    col_type() {
        return "TEXT";
    }
    static const char *
    server_text() {
        return "unicode: \xC3\xA9\xC3\xA8\xE2\x82\xAC";
    }
    // TEXT has no binary decoder in this module -> the client requests TEXT result format.
    static protocol_data_format
    expected_result_format() {
        return protocol_data_format::Text;
    }
};

template <typename T>
class ScalarRoundTrip : public DataTypesRoundTrip {};

using ScalarTypes = ::testing::Types<ScalarSmallint, ScalarInteger, ScalarBigint, ScalarBigintMin, ScalarBoolean, ScalarText>;
TYPED_TEST_SUITE(ScalarRoundTrip, ScalarTypes);

TYPED_TEST(ScalarRoundTrip, BinaryParamTypedResult) {
    using P       = TypeParam;
    auto      &db = *this->db_;
    const auto v  = P::value();

    const std::string create = std::string("CREATE TEMP TABLE st (v ") + P::col_type() + ")";
    ASSERT_TRUE(db.execute(create, discard_query, discard_error).await());

    // Insert via typed binary parameter.
    ASSERT_TRUE(db.prepare("st_ins", "INSERT INTO st (v) VALUES ($1)", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(
        db.execute("st_ins", params(v), [](transaction &, results) {}, [](error::db_error e) { FAIL() << "insert: " << e.what(); }).await());

    // (a) Read back via prepared SELECT -> binary result column -> typed decode.
    ASSERT_TRUE(db.prepare("st_sel", "SELECT v FROM st", type_oid_sequence{}, discard_prepare, discard_error).await());
    bool decoded = false;
    ASSERT_TRUE(db.execute(
                      "st_sel", params(),
                      [&](transaction &, results r) {
                          ASSERT_EQ(r.size(), 1u);
                          ASSERT_FALSE(r[0][0].is_null());
                          EXPECT_EQ(r.field(0).format_code, P::expected_result_format());
                          EXPECT_EQ(r[0][0].template as<typename P::cpp_t>(), v);
                          decoded = true;
                      },
                      [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(decoded);

    // (b) Server ground truth: render the stored value as text and compare to the
    // canonical PG output. Catches a binary decoder that happens to agree with a
    // matching binary encoder bug.
    bool gt = false;
    ASSERT_TRUE(db.execute(
                      "SELECT v::text FROM st",
                      [&](transaction &, results r) {
                          ASSERT_EQ(r.size(), 1u);
                          EXPECT_EQ(r[0][0].template as<std::string>(), P::server_text());
                          gt = true;
                      },
                      [](error::db_error e) { FAIL() << "gt: " << e.what(); })
                    .await());
    EXPECT_TRUE(gt);
}

} // namespace

// ===========================================================================
// Float / double — exact bit fidelity through the binary path, incl. specials
// ===========================================================================

TEST_F(DataTypesRoundTrip, Float4_ExactValueAndNaNInf) {
    ASSERT_TRUE(db_->prepare("f4", "SELECT $1::float4", type_oid_sequence{oid::float4}, discard_prepare, discard_error).await());

    auto echo_f4 = [&](float in, auto check) {
        ASSERT_TRUE(db_->execute(
                           "f4", params(in),
                           [&](transaction &, results r) {
                               ASSERT_EQ(r.size(), 1u);
                               EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                               check(r[0][0].as<float>());
                           },
                           [](error::db_error e) { FAIL() << e.what(); })
                        .await());
    };

    echo_f4(3.14159f, [](float v) { EXPECT_FLOAT_EQ(v, 3.14159f); });
    echo_f4(std::numeric_limits<float>::quiet_NaN(), [](float v) { EXPECT_TRUE(std::isnan(v)); });
    echo_f4(std::numeric_limits<float>::infinity(), [](float v) { EXPECT_TRUE(std::isinf(v) && v > 0); });
    echo_f4(-std::numeric_limits<float>::infinity(), [](float v) { EXPECT_TRUE(std::isinf(v) && v < 0); });
}

TEST_F(DataTypesRoundTrip, Float8_ExactValueAndNaNInf) {
    ASSERT_TRUE(db_->prepare("f8", "SELECT $1::float8", type_oid_sequence{oid::float8}, discard_prepare, discard_error).await());

    auto echo_f8 = [&](double in, auto check) {
        ASSERT_TRUE(db_->execute(
                           "f8", params(in),
                           [&](transaction &, results r) {
                               ASSERT_EQ(r.size(), 1u);
                               EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                               check(r[0][0].as<double>());
                           },
                           [](error::db_error e) { FAIL() << e.what(); })
                        .await());
    };

    echo_f8(2.718281828459045, [](double v) { EXPECT_DOUBLE_EQ(v, 2.718281828459045); });
    echo_f8(std::numeric_limits<double>::quiet_NaN(), [](double v) { EXPECT_TRUE(std::isnan(v)); });
    echo_f8(std::numeric_limits<double>::infinity(), [](double v) { EXPECT_TRUE(std::isinf(v) && v > 0); });
    echo_f8(-std::numeric_limits<double>::infinity(), [](double v) { EXPECT_TRUE(std::isinf(v) && v < 0); });
}

// ===========================================================================
// BYTEA — non-empty and empty (empty bytea exercises the 0-length value path)
// ===========================================================================

TEST_F(DataTypesRoundTrip, Bytea_RoundTripWithNul) {
    ASSERT_TRUE(db_->prepare("by", "SELECT $1::bytea", type_oid_sequence{oid::bytea}, discard_prepare, discard_error).await());
    const std::vector<byte> payload{
        static_cast<byte>(0xDE), static_cast<byte>(0xAD), static_cast<byte>(0x00), static_cast<byte>(0xBE), static_cast<byte>(0xEF)
    };
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "by", params(payload),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           EXPECT_EQ(r[0][0].as<std::vector<byte>>(), payload);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, EmptyByteaParam_RoundTripsAsZeroLength) {
    // Historical note: an empty bytea once tripped 08P01 (protocol_violation) on the
    // param path. This asserts the value now round-trips to a zero-length result.
    ASSERT_TRUE(
        db_->prepare("eby", "SELECT length($1::bytea) AS n, $1::bytea AS b", type_oid_sequence{oid::bytea}, discard_prepare, discard_error)
            .await());
    const std::vector<byte> empty;
    bool                    ok = false;
    ASSERT_TRUE(db_->execute(
                       "eby", params(empty),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r[0][0].as<int>(), 0);
                           EXPECT_TRUE(r[0][1].as<std::vector<byte>>().empty());
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "empty bytea param: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// UUID
// ===========================================================================

TEST_F(DataTypesRoundTrip, Uuid_RoundTrip) {
    const auto u = qb::uuid::from_string("12345678-1234-5678-1234-567812345678").value();
    ASSERT_TRUE(db_->prepare("uu", "SELECT $1::uuid", type_oid_sequence{oid::uuid}, discard_prepare, discard_error).await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "uu", params(u),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           EXPECT_EQ(r[0][0].as<qb::uuid>(), u);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// NULL
// ===========================================================================

TEST_F(DataTypesRoundTrip, Null_DecodesAsNull) {
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT NULL::int AS n",
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_TRUE(r[0][0].is_null());
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// TIMESTAMP / TIMESTAMPTZ — pinned UTC, fixed instant, single-second tolerance
// ===========================================================================

namespace {
// 2023-01-15 12:34:56.789000 UTC as Unix microseconds (computed once, no mktime).
//   2023-01-15 12:34:56Z == 1673786096 (verified against datetime.timestamp()).
constexpr long long kFixedUtcSeconds = 1673786096LL;
constexpr long long kFixedUtcMicros  = kFixedUtcSeconds * 1000000LL + 789000LL;
} // namespace

TEST_F(DataTypesRoundTrip, Timestamp_FixedInstant_SecondTolerance) {
    const qb::wall_time ts = qb::wall_from_unix_seconds(kFixedUtcSeconds) + std::chrono::microseconds(789000);

    ASSERT_TRUE(db_->prepare("ts_ins", "SELECT $1::timestamp AS t, ($1::timestamp)::text AS t_text", type_oid_sequence{oid::timestamp},
                             discard_prepare, discard_error)
                    .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "ts_ins", params(ts),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           const auto got = r[0][0].as<qb::wall_time>();
                           // Two-part check: the instant is within a 1s band of the expected
                           // value (whole-second agreement), and the sub-second component is
                           // exact (789000 us preserved) via the separate %1000000 assertion.
                           const long long got_us = static_cast<long long>(qb::unix_micros(got));
                           EXPECT_LE(std::llabs(got_us - kFixedUtcMicros), 1000000LL);
                           EXPECT_EQ(qb::unix_micros(got) % 1000000, 789000u);
                           // Independent server oracle over the SAME bound value. A symmetric
                           // client encoder/decoder epoch error can pass the binary round-trip,
                           // but it cannot make PostgreSQL render the wrong instant as this text.
                           EXPECT_EQ(r[0][1].as<std::string>(), "2023-01-15 12:34:56.789");
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, TimestampTZ_FixedInstant_SecondTolerance) {
    const qb::wall_time ts = qb::wall_from_unix_seconds(kFixedUtcSeconds);

    ASSERT_TRUE(
        db_->prepare("tz_ins", "SELECT $1::timestamptz AS t", type_oid_sequence{oid::timestamptz}, discard_prepare, discard_error).await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "tz_ins", params(ts),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           const auto      got   = r[0][0].as<qb::wall_time>();
                           const long long got_s = static_cast<long long>(qb::unix_seconds(got));
                           EXPECT_LE(std::llabs(got_s - kFixedUtcSeconds), 1LL);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// NUMERIC — exact decimal + NaN/±Infinity specials through the binary codec
// ===========================================================================

TEST_F(DataTypesRoundTrip, Numeric_ExactDecimal) {
    ASSERT_TRUE(db_->prepare("num", "SELECT $1::numeric AS n", type_oid_sequence{oid::numeric}, discard_prepare, discard_error).await());
    const numeric n("1234567.891011");
    bool          ok = false;
    ASSERT_TRUE(db_->execute(
                       "num", params(n),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           EXPECT_EQ(r[0][0].as<numeric>().str(), "1234567.891011");
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// REGRESSION (serde audit HIGH #1): as<double>() over the BINARY wire used to read
// sizeof(double) bytes of whatever the column was -> a NUMERIC's NBASE digit-array decoded as a
// raw IEEE-754 double = garbage. It now decodes per the column OID: NUMERIC/int -> converted to
// the float; a column with no numeric meaning (date here) fails LOUDLY instead of returning garbage.
TEST_F(DataTypesRoundTrip, ReadAsDoublePerColumnOidNotGarbage) {
    ASSERT_TRUE(db_->prepare("ad", "SELECT $1::numeric AS n, 42::int8 AS i, '2024-01-01'::date AS d", type_oid_sequence{oid::numeric},
                             discard_prepare, discard_error)
                    .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "ad", params(numeric("1234.5678")),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           EXPECT_NEAR(r[0][0].as<double>(), 1234.5678, 1e-9); // NUMERIC -> double (was garbage)
                           EXPECT_DOUBLE_EQ(r[0][1].as<double>(), 42.0);       // int8 -> double conversion
                           EXPECT_THROW((void) r[0][2].as<double>(),
                                        error::client_error); // date -> not numeric -> loud throw
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// REGRESSION (serde audit HIGH #2): TypeConverter<std::string>::from_binary used to interpret the
// first 4 value bytes as a length prefix and strip them, so as<std::string>() on ANY binary value
// (a bytea here) returned "" or a wrong substring. It now reads the value bytes verbatim. Drives the
// param round-trip too (a bytea bound from a std::vector<char> with leading NULs).
TEST_F(DataTypesRoundTrip, ByteaWithLeadingNulsReadAsStringIsVerbatim) {
    ASSERT_TRUE(db_->prepare("bnul", "SELECT $1::bytea AS b", type_oid_sequence{oid::bytea}, discard_prepare, discard_error).await());
    const std::vector<char> raw{0, 0, 1, 2, 'h', 'i'}; // leading NULs the old prefix-strip would eat
    bool                    ok = false;
    ASSERT_TRUE(db_->execute(
                       "bnul", params(raw),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           ASSERT_FALSE(r[0][0].is_null());
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           EXPECT_EQ(r[0][0].as<std::string>(), std::string("\0\0\x01\x02hi", 6)); // 6 bytes verbatim
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, Numeric_HighPrecision_RealColumn) {
    // Replaces the EdgeCases "HIGHPREC:" TEXT hack: a genuine NUMERIC column round-trip.
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE hp (n NUMERIC)", discard_query, discard_error).await());
    ASSERT_TRUE(
        db_->prepare("hp_ins", "INSERT INTO hp (n) VALUES ($1)", type_oid_sequence{oid::numeric}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("hp_sel", "SELECT n FROM hp", type_oid_sequence{}, discard_prepare, discard_error).await());

    const std::string big = "999999999999999999999999999999.99999999999999999999";
    ASSERT_TRUE(
        db_->execute(
               "hp_ins", params(numeric(big)), [](transaction &, results) {}, [](error::db_error e) { FAIL() << "insert: " << e.what(); })
            .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "hp_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r[0][0].as<numeric>().str(), big);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, Numeric_Specials_NaNAndInfinity) {
    // PG 14+ NUMERIC carries NaN / Infinity / -Infinity sign words. Read them back
    // through the binary codec and confirm canonical text. (Server-side cast to numeric
    // produces the special; the binary decoder must surface the right sign word.)
    ASSERT_TRUE(db_->prepare("nspec", "SELECT $1::numeric AS n", type_oid_sequence{oid::text}, discard_prepare, discard_error).await());
    struct Case {
        const char *in;
        const char *out;
    };
    for (const auto &c : {Case{"NaN", "NaN"}, Case{"Infinity", "Infinity"}, Case{"-Infinity", "-Infinity"}}) {
        bool ok = false;
        ASSERT_TRUE(db_->execute(
                           "nspec", params(std::string(c.in)),
                           [&](transaction &, results r) {
                               ASSERT_EQ(r.size(), 1u);
                               EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                               EXPECT_EQ(r[0][0].as<numeric>().str(), c.out) << "for NUMERIC special " << c.in;
                               ok = true;
                           },
                           [&](error::db_error e) {
                               // Older servers reject NUMERIC Infinity; skip rather than fail.
                               GTEST_SKIP() << "server rejects NUMERIC " << c.in << ": " << e.what();
                           })
                        .await());
        if (::testing::Test::IsSkipped())
            return;
        EXPECT_TRUE(ok);
    }
}

// ===========================================================================
// DATE — ordinary value + ±infinity sentinels
// ===========================================================================

TEST_F(DataTypesRoundTrip, Date_RoundTripThroughRealColumn) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE dt (d DATE)", discard_query, discard_error).await());
    ASSERT_TRUE(db_->prepare("dt_ins", "INSERT INTO dt (d) VALUES ($1)", type_oid_sequence{oid::date}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("dt_sel", "SELECT d FROM dt ORDER BY d", type_oid_sequence{}, discard_prepare, discard_error).await());

    for (const char *iso : {"1970-01-01", "2050-12-31"}) {
        ASSERT_TRUE(db_->execute(
                           "dt_ins", params(qb::date::parse(iso).value()), [](transaction &, results) {},
                           [&](error::db_error e) { FAIL() << "insert " << iso << ": " << e.what(); })
                        .await());
    }
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "dt_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 2u);
                           EXPECT_EQ(r[0][0].as<qb::date>().to_string(), "1970-01-01");
                           EXPECT_EQ(r[1][0].as<qb::date>().to_string(), "2050-12-31");
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, Date_InfinitySentinels_RenderAsText) {
    // DATE 'infinity' / '-infinity' are int32 INT_MAX / INT_MIN on the wire. We do not
    // bind them as qb::date (the civil type cannot represent a sentinel) — assert the
    // server's text rendering through a prepared column so the path is still binary.
    ASSERT_TRUE(db_->prepare("dinf", "SELECT $1::date::text AS d", type_oid_sequence{oid::text}, discard_prepare, discard_error).await());
    for (const char *s : {"infinity", "-infinity"}) {
        bool ok = false;
        ASSERT_TRUE(db_->execute(
                           "dinf", params(std::string(s)),
                           [&](transaction &, results r) {
                               ASSERT_EQ(r.size(), 1u);
                               EXPECT_EQ(r[0][0].as<std::string>(), s);
                               ok = true;
                           },
                           [](error::db_error e) { FAIL() << e.what(); })
                        .await());
        EXPECT_TRUE(ok);
    }
}

// A column gives one value or one error, whichever wire format it came in: query() returns text, a prepared statement binary
// (Huly QB-1284). '9999-12-31'::timestamptz was the year 1816 in both on Linux, 'infinity'::date was 1970-01-01 in text and
// the year -5877611 in binary, and '0044-03-15 BC' the year 44 in text alone.
TEST_F(DataTypesRoundTrip, DatesAndTimestamps_ReadTheSameFromBothFormats) {
    const struct {
        const char *text;
        bool        day; ///< whether the date is one
    } rows[] = {
        {"4714-11-24 00:00:00+00 BC", true},
        {"0044-03-15 12:00:00.5+00 BC", true},
        {"0001-12-31 23:59:59.999999+00 BC", true},
        {"0001-01-01 00:00:00+00", true},
        {"1677-09-21 00:12:43.145224+00", true}, // around the ends of a clock of nanoseconds
        {"1677-09-21 00:12:43.145225+00", true},
        {"1999-12-31 23:59:59.999999+00", true},
        {"2024-03-15 14:30:45.5+00", true},
        {"2262-04-11 23:47:16.854775+00", true},
        {"2262-04-11 23:47:16.854776+00", true},
        {"9999-12-31 23:59:59.999999+00", true},
        {"294276-12-31 23:59:59.999999+00", true},
        {"infinity", false},
        {"-infinity", false},
    };
    // What a field reads as: its value, or the words of its error.
    const auto read = []<typename T>(const auto &field, T) -> std::string {
        try {
            return qb::pg::detail::TypeConverter<T>::to_text(field.template as<T>());
        } catch (const error::client_error &e) {
            return std::string("refused: ") + e.what();
        }
    };
    // json() writes the six digits of a fraction, the server none of its last zeros.
    const auto without_zeros = [](std::string text) {
        if (const auto point = text.find('.'); point != std::string::npos) {
            const auto end  = text.find_first_not_of("0123456789", point + 1);
            const auto last = text.find_last_not_of('0', (end == std::string::npos ? text.size() : end) - 1);
            text.erase(last + 1, (end == std::string::npos ? text.size() : end) - last - 1);
        }
        return text;
    };
    bool ok = false;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        const auto zone = co_await db_->execute("SET TimeZone = 'UTC'");
        EXPECT_TRUE(zone.ok());
        for (std::size_t i = 0; i < std::size(rows); ++i) {
            SCOPED_TRACE(rows[i].text);
            const std::string value = std::string("'") + rows[i].text + "'";
            const std::string sql   = "SELECT " + value + "::timestamptz AS tz, " + value + "::timestamp AS ts, " + value + "::date AS d, "
                                      + value + "::timestamptz::text AS tz_text, " + value + "::date::text AS d_text, ARRAY[" + value
                                      + "::timestamptz] AS tz_array, ARRAY[" + value + "::timestamp] AS ts_array, ARRAY[" + value
                                      + "::date] AS d_array";
            const std::string name  = "both_formats_" + std::to_string(i);
            auto              text  = co_await db_->query(sql);
            const auto        plan  = co_await db_->prepare(name, sql);
            EXPECT_TRUE(text.ok() && plan.ok());
            auto binary = co_await db_->execute(name, params{});
            if (!text.ok() || !binary.ok())
                co_return;
            const auto t = text.result()[0], b = binary.result()[0];
            EXPECT_EQ(b[2].description().format_code, protocol_data_format::Binary);
            for (int column : {0, 1}) {
                const std::string from_text = read(t[column], qb::wall_time{}), from_binary = read(b[column], qb::wall_time{});
                if (from_text.starts_with("refused: ")) {
                    EXPECT_TRUE(from_binary.starts_with("refused: ")) << from_binary;
                    EXPECT_NE(from_binary.find("column::text"), std::string::npos) << from_binary;
                } else {
                    EXPECT_EQ(from_text, from_binary);
                    EXPECT_EQ(qb::pg::detail::TypeConverter<qb::wall_time>::from_text(rows[i].text),
                              qb::pg::detail::TypeConverter<qb::wall_time>::from_text(from_text));
                }
            }
            if (rows[i].day) {
                EXPECT_EQ(read(t[2], qb::date{}), t[4].template as<std::string>());
                EXPECT_EQ(read(b[2], qb::date{}), t[4].template as<std::string>());
            } else {
                EXPECT_NE(read(t[2], qb::date{}).find("column::text"), std::string::npos);
                EXPECT_EQ(read(b[2], qb::date{}), read(t[2], qb::date{}));
                EXPECT_THROW((void) t[0].template as<qb::wall_time>(), error::client_error);
                EXPECT_THROW((void) b[5].template as<std::vector<qb::wall_time>>(), error::client_error);
                EXPECT_THROW((void) t[5].template as<std::vector<qb::wall_time>>(), error::client_error);
            }
            // The way out writes what the server does, and so does the export, for a binary column as for a text one.
            EXPECT_EQ(b[3].template as<std::string>(), rows[i].text);
            const qb::json from_text = text.result().json()[0], from_binary = binary.result().json()[0];
            EXPECT_EQ(from_text["tz"], rows[i].text);
            for (const char *column : {"tz", "ts", "d", "tz_array", "ts_array", "d_array"})
                EXPECT_EQ(without_zeros(from_binary[column].template get<std::string>()), from_text[column].template get<std::string>())
                    << column;
        }
        ok = true;
    }());
    EXPECT_TRUE(ok);
}

// What is written is what is read back, or it is refused before it is sent.
TEST_F(DataTypesRoundTrip, DatesAndTimestamps_WrittenThenReadAreThemselves) {
    using std::chrono::microseconds;
    const std::vector<qb::wall_time> instants{
        std::chrono::ceil<microseconds>(qb::wall_time::min()),
        std::chrono::ceil<microseconds>(qb::wall_from_unix_seconds(-62135596800)), // 0001-01-01, or the clock's first microsecond
        qb::wall_time{} - microseconds(1),
        qb::wall_time{},
        std::chrono::floor<microseconds>(qb::wall_from_unix_seconds(253402300799)), // 9999-12-31, or the clock's last microsecond
        std::chrono::floor<microseconds>(qb::wall_time::max())
    };
    const std::vector<qb::date> days{
        qb::date::from_ymd(-4713, 11, 24), qb::date::from_ymd(-43, 3, 15), qb::date::from_ymd(9999, 12, 31), qb::date::from_ymd(5874897, 12, 31)
    };
    std::size_t same = 0;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        const auto a = co_await db_->prepare("write_tz", "SELECT $1::timestamptz", type_oid_sequence{oid::timestamptz});
        const auto b = co_await db_->prepare("write_date", "SELECT $1::date", type_oid_sequence{oid::date});
        const auto c = co_await db_->prepare("write_end", "SELECT $1::text::timestamptz = 'infinity'", type_oid_sequence{oid::text});
        EXPECT_TRUE(a.ok() && b.ok() && c.ok());
        for (const auto instant : instants) {
            // libc++'s clock goes past what PostgreSQL holds on both sides: there the server, or the converter, says so.
            const std::int64_t s = std::chrono::floor<std::chrono::seconds>(instant.time_since_epoch()).count();
            if (s < -210866803200 || s > 9224318015999)
                continue;
            auto reply = co_await db_->execute("write_tz", params{instant});
            EXPECT_TRUE(reply.ok());
            if (reply.ok() && reply.result()[0][0].template as<qb::wall_time>() == instant)
                ++same;
        }
        for (const auto day : days) {
            auto reply = co_await db_->execute("write_date", params{day});
            EXPECT_TRUE(reply.ok());
            if (reply.ok() && reply.result()[0][0].template as<qb::date>() == day)
                ++same;
        }
        // "No end", bound as its text.
        auto end = co_await db_->execute("write_end", params{std::string("infinity")});
        EXPECT_TRUE(end.ok() && end.result()[0][0].template as<bool>());
    }());
    const auto held = std::count_if(instants.begin(), instants.end(), [](qb::wall_time t) {
        const std::int64_t s = std::chrono::floor<std::chrono::seconds>(t.time_since_epoch()).count();
        return s >= -210866803200 && s <= 9224318015999;
    });
    EXPECT_EQ(same, static_cast<std::size_t>(held) + days.size());
}

// ===========================================================================
// Arrays — 1-D ground-truth, multi-dimensional, NULL elements
// ===========================================================================

TEST_F(DataTypesRoundTrip, IntArray_OneDimensional) {
    ASSERT_TRUE(db_->prepare("ia", "SELECT $1::int[] AS a", type_oid_sequence{oid::int4_array}, discard_prepare, discard_error).await());
    const std::vector<int> a{10, 20, 30, 40};
    bool                   ok = false;
    ASSERT_TRUE(db_->execute(
                       "ia", params(a),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           EXPECT_EQ(r[0][0].as<std::vector<int>>(), a);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// REGRESSION (serde audit): an EMPTY std::vector binds an empty array ('{}'), NOT SQL
// NULL. The server must see a non-NULL value of cardinality 0. (The old add_vector wrote
// add_null() for an empty vector, so `cardinality($1)` came back NULL.)
TEST_F(DataTypesRoundTrip, EmptyIntArrayParam_BindsEmptyArrayNotNull) {
    ASSERT_TRUE(db_->prepare("eia",
                             "SELECT ($1::int[]) IS NOT NULL AS not_null, "
                             "cardinality($1::int[]) AS card",
                             type_oid_sequence{oid::int4_array}, discard_prepare, discard_error)
                    .await());
    const std::vector<int> empty;
    bool                   ok = false;
    ASSERT_TRUE(db_->execute(
                       "eia", params(empty),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_TRUE(r[0][0].as<bool>()); // IS NOT NULL
                           EXPECT_EQ(r[0][1].as<int>(), 0); // empty array, cardinality 0
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// REGRESSION (serde audit): a vector of an element type ABSENT from the old add_vector
// switch (numeric here) used to bind the anyarray pseudo-OID (2277), which PostgreSQL
// rejects. The fixed array-OID map binds numeric[] (1231); the server confirms the value
// bytes are wire-correct by comparing against its own ARRAY literal.
TEST_F(DataTypesRoundTrip, NumericArrayParam_PreviouslyAnyarray_BindsAndMatches) {
    ASSERT_TRUE(db_->prepare("nap", "SELECT $1::numeric[] = ARRAY[1.5,2.5,3.25]::numeric[] AS eq", type_oid_sequence{oid::numeric_array},
                             discard_prepare, discard_error)
                    .await());
    const std::vector<numeric> a{numeric("1.5"), numeric("2.5"), numeric("3.25")};
    bool                       ok = false;
    ASSERT_TRUE(db_->execute(
                       "nap", params(a),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_TRUE(r[0][0].as<bool>()); // server-side array equality
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// Five new array result types (QB-206). The SQL literal is independent of the
// binary parameter encoder. The server checks complete values and element NULL
// positions; client checks cover both simple/Text and prepared/Binary replies.
TEST_F(DataTypesRoundTrip, ExtendedArrays_PreparedBinaryAndSimpleText) {
    auto check = [&]<typename T>(const char *type, const std::vector<std::optional<T>> &input, const char *literal) {
        SCOPED_TRACE(type);
        const std::string array_type   = std::string(type) + "[]";
        const std::string columns      = "SELECT a, cardinality(a), a IS NULL, a[2] IS NULL, a[3] IS NOT NULL, "
                                         "to_jsonb(a) = to_jsonb("
                                         + std::string(literal) + "), a[1:1] AS first_element FROM (SELECT ";
        const std::string prepared_sql = columns + "$1::" + array_type + " AS a) s";
        const std::string name         = std::string("extended_array_") + type;
        ASSERT_TRUE(db_->prepare(name, prepared_sql, type_oid_sequence{}, discard_prepare, discard_error).await());

        auto expected_format = protocol_data_format::Binary;
        bool received        = false;
        auto verify          = [&](transaction &, results r) {
            ASSERT_EQ(r.size(), 1u);
            ASSERT_EQ(r.columns_size(), 7u);
            ASSERT_FALSE(r[0][0].is_null());
            EXPECT_EQ(r.field(0).format_code, expected_format);
            EXPECT_EQ(r[0][1].as<integer>(), static_cast<integer>(input.size()));
            EXPECT_FALSE(r[0][2].as<bool>());
            EXPECT_TRUE(r[0][3].as<bool>());
            EXPECT_TRUE(r[0][4].as<bool>()); // JSON null is present; the second slot is SQL NULL.
            EXPECT_TRUE(r[0][5].as<bool>()) << "the server rejected the bound array's value";
            EXPECT_EQ(r[0][0].template as<std::vector<std::optional<T>>>(), input);
            EXPECT_THROW((void) r[0][0].template as<std::vector<T>>(), error::value_is_null);
            EXPECT_EQ(r[0][6].template as<std::vector<T>>(), (std::vector<T>{*input.front()}));
            const auto projection = r.json();
            ASSERT_TRUE(projection[0]["a"].is_string());
            EXPECT_EQ(detail::parse_pg_array_text<std::optional<T>>(projection[0]["a"].get<std::string>()), input);
            received = true;
        };
        auto failed = [](const error::db_error &err) {
            FAIL() << err.what();
        };
        ASSERT_TRUE(db_->execute(name, params(input), verify, failed).await());
        EXPECT_TRUE(received);

        expected_format = protocol_data_format::Text;
        received        = false;
        ASSERT_TRUE(db_->execute(columns + literal + " AS a) s", verify, failed).await());
        EXPECT_TRUE(received);

        // Empty array, SQL NULL array and NULL element are three separate values.
        // An empty vector must bind as a present array with cardinality zero.
        const std::string empty_name = name + "_empty";
        const std::string empty_sql =
            "SELECT $1::" + array_type + ", NULL::" + array_type + ", cardinality($1::" + array_type + "), $1 IS NULL";
        ASSERT_TRUE(db_->prepare(empty_name, empty_sql, type_oid_sequence{}, discard_prepare, discard_error).await());
        bool empty_received = false;
        ASSERT_TRUE(db_->execute(
                           empty_name, params(std::vector<T>{}),
                           [&](transaction &, results r) {
                               ASSERT_EQ(r.size(), 1u);
                               ASSERT_FALSE(r[0][0].is_null());
                               EXPECT_TRUE(r[0][1].is_null());
                               EXPECT_EQ(r[0][2].as<integer>(), 0);
                               EXPECT_FALSE(r[0][3].as<bool>());
                               EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                               EXPECT_TRUE(r[0][0].template as<std::vector<T>>().empty());
                               EXPECT_TRUE(r[0][0].template as<std::optional<std::vector<T>>>().has_value());
                               EXPECT_FALSE(r[0][1].template as<std::optional<std::vector<T>>>().has_value());
                               empty_received = true;
                           },
                           failed)
                        .await());
        EXPECT_TRUE(empty_received);

        // Ask PostgreSQL to parse our text renderer too. A local encoder/decoder
        // pair agreeing on a bad quoting rule cannot satisfy this assertion.
        const std::string text_name = name + "_text";
        ASSERT_TRUE(db_->prepare(text_name, prepared_sql, type_oid_sequence{oid::text}, discard_prepare, discard_error).await());
        expected_format = protocol_data_format::Binary;
        received        = false;
        ASSERT_TRUE(db_->execute(text_name, params(detail::render_pg_array_text(input)), verify, failed).await());
        EXPECT_TRUE(received);
    };

    using detail::TypeConverter;
    check("uuid",
          std::vector<std::optional<qb::uuid>>{
              TypeConverter<qb::uuid>::from_text("00112233-4455-6677-8899-aabbccddeeff"), std::nullopt,
              TypeConverter<qb::uuid>::from_text("ffeeddcc-bbaa-9988-7766-554433221100")
          },
          "ARRAY['00112233-4455-6677-8899-aabbccddeeff'::uuid,NULL,'ffeeddcc-bbaa-9988-7766-554433221100'::uuid]");
    check("timestamptz",
          std::vector<std::optional<qb::wall_time>>{
              qb::wall_from_unix_seconds(946684800) + std::chrono::microseconds(1), std::nullopt,
              qb::wall_from_unix_seconds(0) - std::chrono::microseconds(1)
          },
          "ARRAY['2000-01-01 00:00:00.000001+00'::timestamptz,NULL,'1969-12-31 23:59:59.999999+00'::timestamptz]");
    check("numeric", std::vector<std::optional<numeric>>{numeric("1234.5600"), std::nullopt, numeric("-0.0001")},
          "ARRAY[1234.5600::numeric,NULL,-0.0001::numeric]");
    const auto document = qb::json::parse(R"({"k":["a,b","\"","\\","NULL"],"pair":[[1,2],3]})");
    // Direct-initialised: MSVC with nlohmann 3.12 cannot copy-initialise std::optional<qb::json> from a const qb::json.
    check("json", std::vector<std::optional<qb::json>>{std::optional<qb::json>(document), std::nullopt, qb::json::parse("null")},
          R"(ARRAY[$pg206${"k":["a,b","\"","\\","NULL"],"pair":[[1,2],3]}$pg206$::json,NULL,'null'::json])");
    check("jsonb", std::vector<std::optional<qb::jsonb>>{qb::jsonb(document), std::nullopt, qb::jsonb(qb::json::parse("null"))},
          R"(ARRAY[$pg206${"k":["a,b","\"","\\","NULL"],"pair":[[1,2],3]}$pg206$::jsonb,NULL,'null'::jsonb])");
}

TEST_F(DataTypesRoundTrip, IntArray_MultiDimensional_IsRefusedLoudly) {
    // ndim > 1: the binary array header carries 2 dims, and a flat std::vector cannot hold the
    // shape. Until 3.2 the decoder flattened row-major in silence (Huly QB-109); it throws
    // `field_type_mismatch` now, and the SQL-side `unnest` the message recommends is what a
    // caller who wants the elements in order reads instead -- proved against the same value.
    ASSERT_TRUE(db_->prepare("ia2", "SELECT ARRAY[[1,2,3],[4,5,6]]::int[] AS a", type_oid_sequence{}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("ia2u", "SELECT ARRAY(SELECT unnest(ARRAY[[1,2,3],[4,5,6]]::int[])) AS a", type_oid_sequence{}, discard_prepare,
                             discard_error)
                    .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "ia2", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           // Two throw checks inside ONE macro argument: MSVC gives every token of a
                           // multi-line macro invocation the same __LINE__, so two EXPECT_THROW here
                           // would define the same goto label twice (C2045). Checked by hand instead.
                           const auto refused = [&](auto &&read) {
                               try {
                                   read();
                                   return false;
                               } catch (const error::field_type_mismatch &) {
                                   return true;
                               }
                           };
                           EXPECT_TRUE(refused([&] { (void) r[0][0].as<std::vector<int>>(); }));
                           EXPECT_TRUE(refused([&] { (void) r[0][0].as<std::vector<std::optional<int>>>(); }));
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
    ok = false;
    ASSERT_TRUE(db_->execute(
                       "ia2u", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r[0][0].as<std::vector<int>>(), (std::vector<int>{1, 2, 3, 4, 5, 6}));
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, TextArray_WithNullElement_ThrowsUnlessOptional) {
    // A NULL element on the wire is element length = -1. std::vector<std::string> cannot
    // represent SQL NULL: until 3.2 the decoder default-constructed the slot (an empty string
    // indistinguishable from one the database held, Huly QB-109); it throws `value_is_null` now,
    // and std::vector<std::optional<std::string>> is the way to read the column -- both proved
    // against a value the server confirms holds a NULL (so the -1 length path is what runs, not
    // two empty strings).
    ASSERT_TRUE(db_->prepare("ta",
                             "SELECT a, (a[2] IS NULL) AS mid_is_null "
                             "FROM (SELECT ARRAY['a', NULL, 'c']::text[] AS a) s",
                             type_oid_sequence{}, discard_prepare, discard_error)
                    .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "ta", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           // Server confirms element 2 is genuinely NULL.
                           EXPECT_TRUE(r[0][1].as<bool>());
                           EXPECT_THROW((void) r[0][0].as<std::vector<std::string>>(), error::value_is_null);
                           const auto v = r[0][0].as<std::vector<std::optional<std::string>>>();
                           ASSERT_EQ(v.size(), 3u);
                           EXPECT_EQ(v[0], "a");
                           EXPECT_FALSE(v[1].has_value()); // SQL NULL, distinguishable from ""
                           EXPECT_EQ(v[2], "c");
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, OptionalElementArrayParam_BindsNullElements) {
    // The parameter side of the same contract: a std::vector<std::optional<int>> binds its
    // nullopt as a NULL element (length -1, has-null flag raised), which the server can see.
    ASSERT_TRUE(
        db_->prepare("oap",
                     "SELECT $1::int[] = ARRAY[1, NULL, 3]::int[] AS same, ($1::int[])[2] IS NULL AS mid_is_null, cardinality($1::int[]) AS n",
                     type_oid_sequence{oid::int4_array}, discard_prepare, discard_error)
            .await());
    const std::vector<std::optional<int>> a{1, std::nullopt, 3};
    bool                                  ok = false;
    ASSERT_TRUE(db_->execute(
                       "oap", params(a),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_TRUE(r[0][0].as<bool>()); // element-wise equal, NULL included
                           EXPECT_TRUE(r[0][1].as<bool>()); // the NULL landed as a NULL
                           EXPECT_EQ(r[0][2].as<int>(), 3); // and the array kept its length
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// Temporal / array battery preserved verbatim from the monolith (binary path)
// ===========================================================================

TEST_F(DataTypesRoundTrip, DateTimeNumericIntArray_BinaryRoundTrip) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE dtna_test "
                             "(d DATE, t TIME WITHOUT TIME ZONE, n NUMERIC(20,6), a INT[])",
                             discard_query, discard_error)
                    .await());
    ASSERT_TRUE(db_->prepare("dtna_ins", "INSERT INTO dtna_test (d, t, n, a) VALUES ($1, $2, $3, $4)",
                             {oid::date, oid::time, oid::numeric, oid::int4_array}, discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->prepare("dtna_sel", "SELECT d, t, n, a FROM dtna_test", type_oid_sequence{}, discard_prepare, discard_error).await());

    const qb::date         d = qb::date::parse("2024-03-15").value();
    const qb::time_of_day  t = qb::time_of_day::from_hms(14, 30, 45, 123456);
    const numeric          n("1234567.891011");
    const std::vector<int> a{10, 20, 30, 40};

    ASSERT_TRUE(
        db_->execute(
               "dtna_ins", params(d, t, n, a), [](transaction &, results) {}, [](error::db_error e) { FAIL() << "insert: " << e.what(); })
            .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "dtna_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           const auto &row = r[0];
                           EXPECT_EQ(row[0].as<qb::date>().to_string(), "2024-03-15");
                           EXPECT_EQ(row[1].as<qb::time_of_day>().to_string(), "14:30:45.123456");
                           EXPECT_EQ(row[2].as<numeric>().str(), "1234567.891011");
                           EXPECT_EQ(row[3].as<std::vector<int>>(), a);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, IntervalTimetzArrays_BinaryRoundTrip) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE ita_test AS SELECT "
                             "interval '1 month 2 days 03:04:05' AS iv, "
                             "timetz '14:30:45+02:00' AS tz, "
                             "ARRAY[10,20,30]::bigint[] AS ba, "
                             "ARRAY[1.5,2.5]::float8[] AS fa, "
                             "ARRAY[true,false,true]::bool[] AS bo",
                             discard_query, discard_error)
                    .await());
    ASSERT_TRUE(
        db_->prepare("ita_sel", "SELECT iv, tz, ba, fa, bo FROM ita_test", type_oid_sequence{}, discard_prepare, discard_error).await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "ita_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           const auto &row = r[0];
                           EXPECT_EQ(row[0].as<std::chrono::seconds>().count(), 2775845); // EXTRACT(EPOCH)
                           EXPECT_EQ(row[1].as<qb::time_of_day_tz>().to_string(), "14:30:45+02:00");
                           EXPECT_EQ(row[2].as<std::vector<bigint>>(), (std::vector<bigint>{10, 20, 30}));
                           EXPECT_EQ(row[3].as<std::vector<double>>(), (std::vector<double>{1.5, 2.5}));
                           EXPECT_EQ(row[4].as<std::vector<bool>>(), (std::vector<bool>{true, false, true}));
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, NetworkBitTypes_RouteAsText) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE nbt_test AS SELECT "
                             "inet '192.168.1.10' AS a, cidr '10.0.0.0/8' AS c, "
                             "macaddr '08:00:2b:01:02:03' AS m, bit '101' AS b, varbit '1101' AS v, "
                             "point '(1,2)' AS p, int4range(1,10) AS r, pg_lsn '0/16B3748' AS l",
                             discard_query, discard_error)
                    .await());
    ASSERT_TRUE(
        db_->prepare("nbt_sel", "SELECT a, c, m, b, v, p, r, l FROM nbt_test", type_oid_sequence{}, discard_prepare, discard_error).await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "nbt_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           const auto &row = r[0];
                           EXPECT_EQ(row[0].as<std::string>(), "192.168.1.10");
                           EXPECT_EQ(row[1].as<std::string>(), "10.0.0.0/8");
                           EXPECT_EQ(row[2].as<std::string>(), "08:00:2b:01:02:03");
                           EXPECT_EQ(row[3].as<std::string>(), "101");
                           EXPECT_EQ(row[4].as<std::string>(), "1101");
                           EXPECT_EQ(row[5].as<std::string>(), "(1,2)");
                           EXPECT_EQ(row[6].as<std::string>(), "[1,10)");
                           EXPECT_EQ(row[7].as<std::string>(), "0/16B3748");
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, QbCivilTypes_BinaryRoundTrip) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE qct_test (d DATE, t TIME, z TIMETZ, iv INTERVAL)", discard_query, discard_error).await());
    ASSERT_TRUE(db_->prepare("qct_ins", "INSERT INTO qct_test (d, t, z, iv) VALUES ($1, $2, $3, $4)",
                             {oid::date, oid::time, oid::timetz, oid::interval}, discard_prepare, discard_error)
                    .await());
    ASSERT_TRUE(db_->prepare("qct_sel", "SELECT d, t, z, iv FROM qct_test", type_oid_sequence{}, discard_prepare, discard_error).await());

    const qb::date              d = qb::date::from_ymd(2024, 3, 15);
    const qb::time_of_day       t = qb::time_of_day::from_hms(14, 30, 45, 123456);
    const qb::time_of_day_tz    z = qb::time_of_day_tz::from_hms_offset(14, 30, 45, 0, 7200);
    const qb::calendar_interval iv{1, 2, std::chrono::microseconds{11045000000LL}};

    ASSERT_TRUE(
        db_->execute(
               "qct_ins", params(d, t, z, iv), [](transaction &, results) {}, [](error::db_error e) { FAIL() << "insert: " << e.what(); })
            .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "qct_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           const auto &row = r[0];
                           EXPECT_EQ(row[0].as<qb::date>().to_string(), "2024-03-15");
                           EXPECT_EQ(row[1].as<qb::time_of_day>().to_string(), "14:30:45.123456");
                           EXPECT_EQ(row[2].as<qb::time_of_day_tz>().to_string(), "14:30:45+02:00");
                           const auto got = row[3].as<qb::calendar_interval>();
                           EXPECT_EQ(got.months, 1);
                           EXPECT_EQ(got.days, 2);
                           EXPECT_EQ(got.micros.count(), 11045000000LL);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// JSON / JSONB — assert canonical decoded shape, fail loudly (no self-normalize)
// ===========================================================================

TEST_F(DataTypesRoundTrip, Json_RoundTripPreservesStructure) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE j_test (j JSON)", discard_query, discard_error).await());
    // NB: j_test has only the `j` column — a `RETURNING id` here is 42703 (no such column).
    ASSERT_TRUE(
        db_->prepare("j_ins", "INSERT INTO j_test (j) VALUES ($1)", type_oid_sequence{oid::json}, discard_prepare, discard_error).await());

    const qb::json in = {
        {"id", 12345},
        {"name", "JSON Test"},
        {"tags", {"database", "postgres", "json"}},
        {"details", {{"active", true}, {"version", 1.5}, {"metadata", nullptr}}}
    };

    ASSERT_TRUE(
        db_->execute("j_ins", params(in), [](transaction &, results) {}, [](error::db_error e) { FAIL() << "insert: " << e.what(); }).await());

    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT j FROM j_test",
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           ASSERT_FALSE(r[0][0].is_null());
                           const qb::json out = r[0][0].as<qb::json>();
                           EXPECT_EQ(out["id"].get<int>(), 12345);
                           EXPECT_EQ(out["name"].get<std::string>(), "JSON Test");
                           ASSERT_TRUE(out["tags"].is_array());
                           EXPECT_EQ(out["tags"].size(), 3u);
                           EXPECT_EQ(out["tags"][0].get<std::string>(), "database");
                           ASSERT_TRUE(out["details"].is_object());
                           EXPECT_TRUE(out["details"]["active"].get<bool>());
                           EXPECT_DOUBLE_EQ(out["details"]["version"].get<double>(), 1.5);
                           EXPECT_TRUE(out["details"]["metadata"].is_null());
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, Jsonb_CanonicalShape) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE jb_test (jb JSONB)", discard_query, discard_error).await());
    ASSERT_TRUE(
        db_->prepare("jb_ins", "INSERT INTO jb_test (jb) VALUES ($1)", type_oid_sequence{oid::jsonb}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->prepare("jb_sel", "SELECT jb FROM jb_test", type_oid_sequence{}, discard_prepare, discard_error).await());

    // The old brace form constructed an array of [key,value] pairs. The
    // decoder used to rewrite that valid JSONB array into an object, masking
    // the fixture error. State the object shape before the wire round trip.
    const qb::jsonb in(
        qb::json::parse(R"({"user":{"id":42,"name":"JSONB User","active":true},"roles":["editor","reviewer"],"scores":[98.5,87.0]})"));
    ASSERT_TRUE(in.is_object());

    ASSERT_TRUE(
        db_->execute("jb_ins", params(in), [](transaction &, results) {}, [](error::db_error e) { FAIL() << "insert: " << e.what(); }).await());

    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "jb_sel", params(),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r.field(0).format_code, protocol_data_format::Binary);
                           const qb::jsonb out = r[0][0].as<qb::jsonb>();
                           // Canonical shape — assert exact, no warning downgrade.
                           ASSERT_TRUE(out.is_object());
                           EXPECT_EQ(out["user"]["id"].get<int>(), 42);
                           EXPECT_EQ(out["user"]["name"].get<std::string>(), "JSONB User");
                           EXPECT_TRUE(out["user"]["active"].get<bool>());
                           ASSERT_TRUE(out["roles"].is_array());
                           EXPECT_EQ(out["roles"].size(), 2u);
                           EXPECT_EQ(out["roles"][0].get<std::string>(), "editor");
                           ASSERT_TRUE(out["scores"].is_array());
                           EXPECT_DOUBLE_EQ(out["scores"][0].get<double>(), 98.5);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << "select: " << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

TEST_F(DataTypesRoundTrip, Jsonb_Containment_Operator) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE jbc (jb JSONB)", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute(R"(INSERT INTO jbc (jb) VALUES ('{"a":1,"b":2}'::jsonb))", discard_query, discard_error).await());
    ASSERT_TRUE(
        db_->prepare("jbc_sel", "SELECT count(*)::int FROM jbc WHERE jb @> $1", type_oid_sequence{oid::jsonb}, discard_prepare, discard_error)
            .await());
    // NB: `qb::jsonb{{"a", 1}}` is the nlohmann brace-init ambiguity — a SINGLE pair becomes the
    // array `[["a",1]]`, not the object `{"a":1}`, so `jb @> $1` would be false (count 0).
    // Build the object unambiguously via parse() so the containment predicate matches.
    const qb::jsonb probe = qb::jsonb(qb::json::parse(R"({"a":1})"));
    bool            ok    = false;
    ASSERT_TRUE(db_->execute(
                       "jbc_sel", params(probe),
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r[0][0].as<int>(), 1);
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// resultset -> JSON projection (text rendering of a mixed row set)
// ===========================================================================

TEST_F(DataTypesRoundTrip, ResultSet_JsonProjection) {
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE rj (id INT, s SMALLINT, t TEXT, b BOOLEAN, n TEXT)", discard_query, discard_error).await());
    ASSERT_TRUE(db_->execute("INSERT INTO rj VALUES (1,123,'Text value',true,NULL),"
                             "(2,456,'Another text',false,NULL)",
                             discard_query, discard_error)
                    .await());
    bool ok = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT s AS smallint_val, t AS text_val, b AS boolean_val, "
                       "n AS null_val FROM rj ORDER BY id",
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 2u);
                           const qb::json j = r.json();
                           ASSERT_TRUE(j.is_array());
                           ASSERT_EQ(j.size(), 2u);
                           EXPECT_EQ(j[0]["smallint_val"], "123");
                           EXPECT_EQ(j[0]["text_val"], "Text value");
                           EXPECT_EQ(j[0]["boolean_val"], "t");
                           EXPECT_TRUE(j[0]["null_val"].is_null());
                           EXPECT_EQ(j[1]["smallint_val"], "456");
                           EXPECT_EQ(j[1]["boolean_val"], "f");
                           ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(ok);
}

// ===========================================================================
// Transport coverage — same expectation through callback and coroutine paths
// ===========================================================================

TEST_F(DataTypesRoundTrip, IntegerRoundTrip_CallbackAndCoroutine) {
    constexpr integer expected = 987654321;
    ASSERT_TRUE(db_->execute("CREATE TEMP TABLE rt (v INT)", discard_query, discard_error).await());
    ASSERT_TRUE(db_->prepare("rt_ins", "INSERT INTO rt (v) VALUES ($1)", type_oid_sequence{oid::int4}, discard_prepare, discard_error).await());
    ASSERT_TRUE(db_->execute("rt_ins", params(expected), [](transaction &, results) {}, [](error::db_error e) { FAIL() << e.what(); }).await());

    // callback
    bool cb_ok = false;
    ASSERT_TRUE(db_->execute(
                       "SELECT v FROM rt",
                       [&](transaction &, results r) {
                           ASSERT_EQ(r.size(), 1u);
                           EXPECT_EQ(r[0][0].as<integer>(), expected);
                           cb_ok = true;
                       },
                       [](error::db_error e) { FAIL() << e.what(); })
                    .await());
    EXPECT_TRUE(cb_ok);

    // coroutine
    bool        coro_ok = false;
    std::string coro_err;
    qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
        auto reply = co_await db_->query("SELECT v FROM rt");
        if (!reply.ok()) {
            coro_err = reply.error().what();
            co_return;
        }
        if (reply.result().size() != 1u) {
            coro_err = "expected 1 row, got " + std::to_string(reply.result().size());
            co_return;
        }
        coro_ok = reply.result()[0][0].as<integer>() == expected;
    }());
    EXPECT_TRUE(coro_ok) << coro_err;
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
