/**
 * @file typeconverter-temporal.cpp
 * @brief Unit tests for the PostgreSQL temporal converters mapped onto the qb civil
 *        vocabulary: DATE (qb::date), TIME (qb::time_of_day), TIMETZ
 *        (qb::time_of_day_tz), INTERVAL (qb::calendar_interval and the lossy
 *        std::chrono::seconds convenience), and TIMESTAMP (qb::wall_time).
 *
 * Anchored to PostgreSQL `*_send()` ground truth (value bytes — the protocol layer
 * strips the per-field length prefix before from_binary sees them). Split out of the
 * legacy monolith `test-data-types.cpp` (temporal tests).
 *
 * Sign / epoch contracts (verified against type_converter.cpp):
 *  - DATE wire = int32 days since 2000-01-01; qb::date counts days since 1970.
 *  - TIME wire = int64 micros since midnight.
 *  - TIMETZ wire = int64 micros + int32 zone seconds WEST of UTC; qb::time_of_day_tz
 *    stores an east-positive offset (the decoder negates).
 *  - INTERVAL wire = int64 micros + int32 days + int32 months.
 *  - TIMESTAMP wire = int64 micros since 2000-01-01.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include "../../shared/interval_texts.h"
#include "../../shared/pg_wire_ground_truth.hpp"
#include <qbm/pgsql/pgsql.h>

using namespace qb::pg;
using namespace qb::pg::detail;
using qb::pg::test::hex_to_bytes;

// to_binary emits [4-byte length prefix][value]; the wire field is value-only.
static std::vector<byte>
strip_prefix(std::vector<byte> b) {
    if (b.size() < sizeof(integer))
        throw std::out_of_range("binary value is shorter than its length prefix");
    b.erase(b.begin(), b.begin() + sizeof(integer));
    return b;
}

TEST(TypeConverterTemporalFixture, StripPrefixRejectsShortBuffers) {
    EXPECT_THROW((void) strip_prefix({}), std::out_of_range);
    EXPECT_THROW((void) strip_prefix(std::vector<byte>(sizeof(integer) - 1, byte{})), std::out_of_range);
}

// ----------------------------------------------------------------------------
// get_oid() for the temporal converters
// ----------------------------------------------------------------------------

TEST(TypeConverterTemporalOid, KnownOids) {
    EXPECT_EQ(TypeConverter<qb::date>::get_oid(), 1082);
    EXPECT_EQ(TypeConverter<qb::time_of_day>::get_oid(), 1083);
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::get_oid(), 1266);
    EXPECT_EQ(TypeConverter<qb::calendar_interval>::get_oid(), 1186);
    EXPECT_EQ(TypeConverter<std::chrono::seconds>::get_oid(), 1186); // lossy INTERVAL convenience
}

// ----------------------------------------------------------------------------
// DATE / TIME / TIMETZ binary against PostgreSQL ground truth
// ----------------------------------------------------------------------------

// Real *_send() bytes decode to the actual civil value — NOT the 2000-01-01 epoch
// base (the unprefixed-field regression).
TEST(TypeConverterTemporalBinary, CivilTypesAgainstPostgresGroundTruth) {
    // DATE 2024-03-15 = 8840 days since 2000 = 19797 days since 1970.
    auto d = TypeConverter<qb::date>::from_binary(hex_to_bytes("00002288"));
    EXPECT_EQ(d.to_string(), "2024-03-15");
    EXPECT_EQ(d.days_since_epoch(), 19797);

    // TIME 14:30:45.123456 = 52245123456 micros since midnight (timetz_send w/o zone).
    auto t = TypeConverter<qb::time_of_day>::from_binary(hex_to_bytes("0000000c2a0d5180"));
    EXPECT_EQ(t.to_string(), "14:30:45.123456");

    // TIMETZ 14:30:45+02:00 — wire zone is west-positive (-7200), decoder negates to
    // east-positive (+7200).
    auto z = TypeConverter<qb::time_of_day_tz>::from_binary(hex_to_bytes("0000000c2a0b6f40ffffe3e0"));
    EXPECT_EQ(z.tod.since_midnight().count(), 52245000000LL);
    EXPECT_EQ(z.offset.count(), 7200);
    EXPECT_EQ(z.to_string(), "14:30:45+02:00");

    // TIMETZ 08:00:00-05:00.
    auto z2 = TypeConverter<qb::time_of_day_tz>::from_binary(hex_to_bytes("00000006b49d200000004650"));
    EXPECT_EQ(z2.offset.count(), -18000);
    EXPECT_EQ(z2.to_string(), "08:00:00-05:00");
}

// Regression: DATE/TIME/TIMETZ from_binary must decode the unprefixed wire field,
// not read 4 bytes past it. We reproduce the real wire buffer by serializing then
// dropping the length prefix; the legacy prefixed shape must decode identically.
TEST(TypeConverterTemporalBinary, UnprefixedFieldDecode) {
    {
        qb::date          d_in = qb::date::parse("2024-03-15").value();
        std::vector<byte> prefixed;
        TypeConverter<qb::date>::to_binary(d_in, prefixed);
        ASSERT_EQ(prefixed.size(), 8u); // 4 prefix + 4 value
        std::vector<byte> wire = strip_prefix(prefixed);
        ASSERT_EQ(wire.size(), 4u);
        qb::date d_wire = TypeConverter<qb::date>::from_binary(wire);
        EXPECT_EQ(d_wire, d_in);
        EXPECT_EQ(d_wire.to_string(), "2024-03-15"); // not the 2000-01-01 epoch base
        EXPECT_EQ(TypeConverter<qb::date>::from_binary(prefixed), d_in);
    }
    {
        qb::time_of_day   t_in = qb::time_of_day::from_hms(14, 30, 45, 123456);
        std::vector<byte> prefixed;
        TypeConverter<qb::time_of_day>::to_binary(t_in, prefixed);
        ASSERT_EQ(prefixed.size(), 12u); // 4 prefix + 8 value
        std::vector<byte> wire = strip_prefix(prefixed);
        ASSERT_EQ(wire.size(), 8u);
        qb::time_of_day t_wire = TypeConverter<qb::time_of_day>::from_binary(wire);
        EXPECT_EQ(t_wire, t_in);
        EXPECT_EQ(t_wire.to_string(), "14:30:45.123456"); // not 00:00:00
        EXPECT_EQ(TypeConverter<qb::time_of_day>::from_binary(prefixed), t_in);
    }
    {
        qb::time_of_day_tz z_in = qb::time_of_day_tz::from_hms_offset(14, 30, 45, 0, 7200);
        std::vector<byte>  prefixed;
        TypeConverter<qb::time_of_day_tz>::to_binary(z_in, prefixed);
        ASSERT_EQ(prefixed.size(), 16u); // 4 prefix + 12 value
        std::vector<byte> wire = strip_prefix(prefixed);
        ASSERT_EQ(wire.size(), 12u);
        qb::time_of_day_tz z_wire = TypeConverter<qb::time_of_day_tz>::from_binary(wire);
        EXPECT_EQ(z_wire, z_in);
        EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::from_binary(prefixed), z_in);
    }
}

// to_binary -> from_binary round-trips for the civil types (length-prefixed form).
TEST(TypeConverterTemporalBinary, CivilTypesRoundTrip) {
    auto rt = [](auto v) {
        using T = decltype(v);
        std::vector<byte> b;
        TypeConverter<T>::to_binary(v, b);
        return TypeConverter<T>::from_binary(b);
    };
    EXPECT_EQ(rt(qb::date::from_ymd(1999, 12, 31)), qb::date::from_ymd(1999, 12, 31));
    EXPECT_EQ(rt(qb::time_of_day::from_hms(23, 59, 59, 999999)), qb::time_of_day::from_hms(23, 59, 59, 999999));
    EXPECT_EQ(rt(qb::time_of_day_tz::from_hms_offset(8, 0, 0, 0, -18000)), qb::time_of_day_tz::from_hms_offset(8, 0, 0, 0, -18000));
    EXPECT_EQ(rt(qb::calendar_interval(13, 5, std::chrono::microseconds{123456})),
              qb::calendar_interval(13, 5, std::chrono::microseconds{123456}));
}

// Binary length prefixes are exactly the documented sizes.
TEST(TypeConverterTemporalBinary, WirePrefixLengths) {
    std::vector<byte> buf;
    TypeConverter<qb::time_of_day>::to_binary(qb::time_of_day::from_hms(14, 30, 45, 123456), buf);
    ASSERT_EQ(buf.size(), 12u);
    integer len;
    std::memcpy(&len, buf.data(), sizeof(integer));
    EXPECT_EQ(ntohl(len), 8); // TIME value is 8 bytes

    std::vector<byte> tzbuf;
    TypeConverter<qb::time_of_day_tz>::to_binary(qb::time_of_day_tz::from_hms_offset(18, 0, 0, 0, 7200), tzbuf);
    EXPECT_EQ(tzbuf.size(), 16u); // 4 length + 8 time + 4 zone
}

// ----------------------------------------------------------------------------
// calendar_interval / std::chrono::seconds binary
// ----------------------------------------------------------------------------

// calendar_interval keeps months/days/micros separate (lossless) — ground truth.
TEST(TypeConverterTemporalBinary, CalendarIntervalGroundTruth) {
    auto iv = TypeConverter<qb::calendar_interval>::from_binary(hex_to_bytes("00000002925553400000000200000001"));
    EXPECT_EQ(iv.months, 1);
    EXPECT_EQ(iv.days, 2);
    EXPECT_EQ(iv.micros.count(), 11045000000LL);        // 03:04:05
    EXPECT_EQ(iv.to_micros().count(), 2775845000000LL); // == PG EXTRACT(EPOCH) * 1e6
}

// Lossy std::chrono::seconds INTERVAL folds days+months into EXTRACT(EPOCH) seconds
// (24h day, 30-day residual month, 365.25-day year), including negatives.
TEST(TypeConverterTemporalBinary, SecondsIntervalGroundTruth) {
    using secs = std::chrono::seconds;
    struct C {
        const char *hex;
        long long   expect;
    };
    const C cases[] = {
        {"00000000000000000000000100000000", 86400},    // 1 day
        {"00000000000000000000000000000001", 2592000},  // 1 month (30 days)
        {"0000000218711a000000000000000000", 9000},     // 2h30m (pure time)
        {"00000002925553400000000200000001", 2775845},  // 1 mon 2 days 03:04:05
        {"0000000000000000ffffffff00000000", -86400},   // -1 day
        {"0000000000000000000000000000000c", 31557600}, // 12 months = 1 year (365.25d)
    };
    for (const auto &c : cases) {
        auto d = TypeConverter<secs>::from_binary(hex_to_bytes(c.hex));
        EXPECT_EQ(d.count(), c.expect) << "hex=" << c.hex;
    }
    // Pure-time duration round-trips (to_binary sets days=months=0).
    std::vector<byte> buf;
    TypeConverter<secs>::to_binary(secs{90061}, buf);
    EXPECT_EQ(TypeConverter<secs>::from_binary(strip_prefix(buf)).count(), 90061);
}

// ----------------------------------------------------------------------------
// TIMESTAMP (qb::wall_time) binary + text
// ----------------------------------------------------------------------------

// Decode the actual instant, not just the int64 read.
TEST(TypeConverterTemporalBinary, WallTimeGroundTruth) {
    // timestamptz '2024-03-15 14:30:45.123456+00' = 763828245123456 us since 2000
    // = 1710513045123456 us since the Unix epoch.
    auto t = TypeConverter<qb::wall_time>::from_binary(hex_to_bytes("0002b6b29f385180"));
    EXPECT_EQ(qb::unix_micros(t), 1710513045123456LL);
}

// Regression: from_binary must reject a 9..11 byte field (heap over-read guard); 8
// (exact) and 12 (legacy prefixed) remain valid.
TEST(TypeConverterTemporalBinary, WallTimeRejectsShortPrefixedBuffer) {
    for (size_t sz : {9u, 10u, 11u}) {
        std::vector<byte> buf(sz, byte{0x01});
        ASSERT_THROW(TypeConverter<qb::wall_time>::from_binary(buf), std::runtime_error)
            << "size " << sz << " must be rejected, not read out of bounds";
    }
    ASSERT_NO_THROW(TypeConverter<qb::wall_time>::from_binary(std::vector<byte>(8, byte{0})));
    ASSERT_NO_THROW(TypeConverter<qb::wall_time>::from_binary(hex_to_bytes("000000080000000000000000")));
}

// A pre-2000 sub-second instant encodes to NEGATIVE pg-epoch micros; from_binary counts
// both sides of the epoch in whole micros and must reproduce the exact instant, not
// truncate toward zero.
TEST(TypeConverterTemporalBinary, WallTimePre2000NegativeMicrosRoundTrip) {
    qb::wall_time in = TypeConverter<qb::wall_time>::from_text("1999-12-31 23:59:59.500000");
    // Pre-2000 => (unix - 2000-epoch) micros are negative, i.e. what the wire carries.
    EXPECT_LT(qb::unix_micros(in), 946684800LL * 1000000LL);
    EXPECT_EQ(qb::unix_micros(in) % 1000000, 500000);

    std::vector<byte> prefixed;
    TypeConverter<qb::wall_time>::to_binary(in, prefixed);
    ASSERT_EQ(prefixed.size(), 12u); // 4 length prefix + 8 value
    std::vector<byte> wire = strip_prefix(prefixed);
    ASSERT_EQ(wire.size(), 8u);

    qb::wall_time out = TypeConverter<qb::wall_time>::from_binary(wire);
    EXPECT_EQ(qb::unix_micros(out), qb::unix_micros(in));
}

TEST(TypeConverterTemporalBinary, QualifiedWallTimeUsesTheSameBinaryContract) {
    const struct {
        const char *hex;
        int64_t     unix_us;
    } cases[] = {
        {"0002b6b29f385180", 1710513045123456LL}, // PostgreSQL ground truth
        {"0000000000000000", 946684800000000LL},  // PostgreSQL epoch
        {"ffffffffffffffff", 946684799999999LL},  // one microsecond before that epoch
        {"fffffffffff85ee0", 946684799500000LL}   // a negative fractional second
    };
    auto expect_value = [](const std::vector<byte> &buffer, int64_t unix_us) {
        EXPECT_EQ(qb::unix_micros(TypeConverter<qb::wall_time>::from_binary(buffer)), unix_us);
        EXPECT_EQ(qb::unix_micros(TypeConverter<const qb::wall_time>::from_binary(buffer)), unix_us);
        EXPECT_EQ(qb::unix_micros(TypeConverter<qb::wall_time &>::from_binary(buffer)), unix_us);
        EXPECT_EQ(qb::unix_micros(TypeConverter<const qb::wall_time &>::from_binary(buffer)), unix_us);
    };
    for (const auto &value : cases) {
        SCOPED_TRACE(value.hex);
        auto wire = hex_to_bytes(value.hex);
        expect_value(wire, value.unix_us);
        auto prefixed = hex_to_bytes("00000008");
        prefixed.insert(prefixed.end(), wire.begin(), wire.end());
        expect_value(prefixed, value.unix_us);
        // Preserve the legacy >=12-byte acceptance, including ignored trailing bytes.
        prefixed.push_back(byte{0x7f});
        expect_value(prefixed, value.unix_us);
    }
    for (std::size_t size = 0; size < 12; ++size) {
        if (size == 8)
            continue;
        SCOPED_TRACE(size);
        const std::vector<byte> buffer(size, byte{0x01});
        const auto              expect_rejection = [&]<typename T>() {
            try {
                (void) TypeConverter<T>::from_binary(buffer);
                ADD_FAILURE() << "malformed timestamp must be rejected";
            } catch (const std::runtime_error &error) {
                EXPECT_STREQ(error.what(), size < 8 ? "Buffer too small for timestamp" : "Malformed timestamp buffer size");
            }
        };
        expect_rejection.template operator()<qb::wall_time>();
        expect_rejection.template operator()<const qb::wall_time>();
        expect_rejection.template operator()<qb::wall_time &>();
        expect_rejection.template operator()<const qb::wall_time &>();
    }
}

// ----------------------------------------------------------------------------
// text-format decoders for the civil/temporal types
// ----------------------------------------------------------------------------

// A simple (text-protocol) query returns these columns as text, so from_text must
// decode the whole value.
TEST(TypeConverterTemporalText, FromTextBehaviors) {
    auto z = TypeConverter<qb::time_of_day_tz>::from_text("14:30:45.123456+02:00");
    EXPECT_EQ(z.tod.to_string(), "14:30:45.123456");
    EXPECT_EQ(z.offset.count(), 7200);
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::to_text(z), "14:30:45.123456+02:00");

    // Negative offset written without minutes on the wire ("-05").
    auto z2 = TypeConverter<qb::time_of_day_tz>::from_text("08:00:00-05");
    EXPECT_EQ(z2.offset.count(), -5 * 3600);
    EXPECT_EQ(z2.tod.to_string(), "08:00:00");

    EXPECT_EQ(TypeConverter<qb::calendar_interval>::from_text("1 mon 2 days 03:04:05"),
              qb::calendar_interval(1, 2, std::chrono::seconds{11045}));
}

// TIME and TIMETZ read the same from both forms: the server writes no trailing zero after the point, and '14:30:45.5' was read as
// five microseconds. What is no time is refused, not read as midnight.
TEST(TypeConverterTemporalText, ATimeReadsTheSameFromBothForms) {
    const auto half = TypeConverter<qb::time_of_day>::from_binary(hex_to_bytes("0000000c2a131060")); // time_send('14:30:45.5')
    EXPECT_EQ(half, qb::time_of_day::from_hms(14, 30, 45, 500000));
    EXPECT_EQ(TypeConverter<qb::time_of_day>::from_text("14:30:45.5"), half);
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::from_text("14:30:45.5+02").tod, half);
    EXPECT_EQ(TypeConverter<qb::time_of_day>::from_text("9:05:3"), qb::time_of_day::from_hms(9, 5, 3)); // a program's, not the server's
    for (const char *text :
         {"noon", "", "14:30", "14-30-45", "14:30-45", "14-30:45", "14:30:4x", "1x:30:45", "14:x0:45", "14:30:45x", "infinity", "02:30:45 PM",
          "-01:00:00", "-1:00:00", "2024-03-15 14:30:45"}) {
        EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_text(text), error::client_error) << text;
        EXPECT_THROW((void) TypeConverter<qb::time_of_day_tz>::from_text(text), error::client_error) << text;
    }
    // The text of one of the two is refused as the other's, as its binary value is.
    EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_text("14:30:45+02"), error::client_error);
    for (const char *text : {"14:30:45", "14:30:45+", "14:30:45+east", "14:30:45+02 PM", "14:30:45 EST"})
        EXPECT_THROW((void) TypeConverter<qb::time_of_day_tz>::from_text(text), error::client_error) << text;
}

// TIME / TIMETZ text round-trips through to_text.
TEST(TypeConverterTemporalText, TimeRoundTrips) {
    qb::time_of_day t1   = qb::time_of_day::from_hms(14, 30, 45, 123456);
    std::string     text = TypeConverter<qb::time_of_day>::to_text(t1);
    EXPECT_EQ(TypeConverter<qb::time_of_day>::from_text(text), t1);

    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::to_text(qb::time_of_day_tz::from_hms_offset(18, 0, 0, 0, 7200)), "18:00:00+02:00");
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::to_text(qb::time_of_day_tz::from_hms_offset(14, 30, 45, 0, (5 * 3600) + (30 * 60))),
              "14:30:45+05:30");
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::to_text(qb::time_of_day_tz::from_hms_offset(8, 0, 0, 0, -8 * 3600)), "08:00:00-08:00");
}

TEST(TypeConverterTemporalText, DateReadsTheWholeSuffixBeforeDiscardingTheTime) {
    using Date    = TypeConverter<qb::date>;
    const auto bc = qb::date::from_ymd(-43, 3, 15);
    for (const char *text :
         {"0044-03-15 BC", "0044-03-15 BC  ", "0044-03-15 12:34:56.5+02 BC  ", "0044-03-15T12:34:56Z BC", "0044-03-15 12:34:56 UTC BC"})
        EXPECT_EQ(Date::from_text(text), bc) << text;
    for (const char *tail : {"", "  ", "T00:00:00Z", " 23:59:59.5-00:00:01 ", " 12:34:56 GMT"})
        EXPECT_EQ(Date::from_text(std::string("2024-02-29") + tail), qb::date::from_ymd(2024, 2, 29)) << tail;
    for (const char *tail :
         {" BC x", " AD", " BC BC", " junk BC", "T", "T12:34", " 25:00:00", " 12:34:56junk", " 12:34:56+01x", " 12:34:56+0200", " 12:34:56 CET",
          " BC\t"})
        EXPECT_THROW((void) Date::from_text(std::string("2024-03-15") + tail), error::client_error) << tail;
}

TEST(TypeConverterTemporalText, TimetzTextKeepsOffsetSeconds) {
    using Zone = TypeConverter<qb::time_of_day_tz>;
    for (const char *text : {"12:34:56-00:00:01", "12:34:56+00:00:01", "12:34:56.123456-05:30:45"}) {
        const auto time = Zone::from_text(text);
        EXPECT_EQ(Zone::to_text(time), text);
        EXPECT_EQ(Zone::from_text(Zone::to_text(time)), time);
    }
}

// DATE and INTERVAL inline to_text / from_text (the converter delegates to
// qb::date::to_string / qb::date::parse and qb::calendar_interval::to_string).
TEST(TypeConverterTemporalText, DateAndIntervalToFromText) {
    // DATE to_text and from_text are the ISO form; what is no date is refused, not read as 1970-01-01.
    qb::date d = qb::date::from_ymd(2024, 3, 15);
    EXPECT_EQ(TypeConverter<qb::date>::to_text(d), "2024-03-15");
    EXPECT_EQ(TypeConverter<qb::date>::from_text("2024-03-15"), d);
    for (const char *text :
         {"not-a-date", "", "2024-03", "2024-13-01", "2024-02-30", "2024-03-15abc", "2024-03-150", "2024-0:-15", "0000-00-00",
          "9999999999-01-01"})
        EXPECT_THROW((void) TypeConverter<qb::date>::from_text(text), error::client_error) << text;
    // A timestamp's text starts with its date.
    EXPECT_EQ(TypeConverter<qb::date>::from_text("2024-03-15 14:30:45.5+00"), d);

    // calendar_interval to_text delegates to qb::calendar_interval::to_string.
    qb::calendar_interval iv(1, 2, std::chrono::microseconds{11045000000LL}); // 1 mon 2 day 03:04:05
    const std::string     txt = TypeConverter<qb::calendar_interval>::to_text(iv);
    EXPECT_EQ(txt, iv.to_string());
    EXPECT_FALSE(txt.empty());
}

TEST(TypeConverterTemporalText, SecondsFromText) {
    using secs = std::chrono::seconds;
    EXPECT_EQ(TypeConverter<secs>::from_text("90 seconds"), secs{90});
    EXPECT_EQ(TypeConverter<secs>::from_text("-5 seconds"), secs{-5});
    EXPECT_EQ(TypeConverter<secs>::from_text("90"), secs{90});
    EXPECT_EQ(TypeConverter<secs>::from_text("02:30:00"), secs{9000});
    EXPECT_EQ(TypeConverter<secs>::from_text("1 day"), secs{86400});
    EXPECT_EQ(TypeConverter<secs>::from_text("-00:00:01"), secs{-1});
    EXPECT_EQ(TypeConverter<secs>::from_text("1 year 2 mons 3 days 04:05:06.789"), secs{31557600 + 63 * 86400 + 14706});
    for (const char *text : {"garbage", "", "90 secondsX"})
        EXPECT_THROW((void) TypeConverter<secs>::from_text(text), error::client_error) << text;
    EXPECT_EQ(TypeConverter<secs>::to_text(secs{90}), "90 seconds");
}

// Timestamp from_text: micro padding (".5" -> 500000), tz offset, malformed -> throw.
TEST(TypeConverterTemporalText, TimestampMicrosAndTz) {
    auto t1 = TypeConverter<qb::wall_time>::from_text("2024-01-01 00:00:00.5");
    EXPECT_EQ(qb::unix_micros(t1) % 1000000, 500000);

    // "+02" trailing zone: 12:00:00+02 == 10:00:00Z, so noz - withtz == 7200s.
    auto withtz = TypeConverter<qb::wall_time>::from_text("2024-01-01 12:00:00+02");
    auto noz    = TypeConverter<qb::wall_time>::from_text("2024-01-01 12:00:00");
    EXPECT_EQ(qb::unix_micros(noz) - qb::unix_micros(withtz), 7200LL * 1000000LL);

    for (const char *utc : {"2024-01-01 12:00:00Z", "2024-01-01 12:00:00 UTC", "2024-01-01 12:00:00 GMT", "2024-01-01 14:00:00 +02"})
        EXPECT_EQ(TypeConverter<qb::wall_time>::from_text(utc), noz) << utc;
    // Another zone's name was passed over, and the instant read as UTC's: another one.
    for (const char *text :
         {"2024-01-01 12:00:00 EST", "2024-01-01 12:00:00 PM", "2024-01-01 12:00:00+", "2024-01-01 12:00:00+02 PM", "bad ts", ""})
        EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_text(text), error::client_error) << text;
}

// PostgreSQL writes at most six digits after the second. Seven to nine are rounded as it rounds them -- nine were read as that many
// microseconds, seventeen minutes of them -- and more throw the module's client_error: never silently mis-scale one.
TEST(TypeConverterTemporalText, TimestampMicrosFractionOverflowThrows) {
    EXPECT_EQ(TypeConverter<qb::wall_time>::from_text("2024-01-01 00:00:00.123456789"),
              TypeConverter<qb::wall_time>::from_text("2024-01-01 00:00:00.123457"));
    EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_text("2024-01-01 00:00:00.1234567890"), qb::pg::error::client_error);
    EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_text("2024-01-01 00:00:00.99999999999999999999"), qb::pg::error::client_error);
}

// A clock reads as PostgreSQL reads it, whatever the type: `read` is PostgreSQL 18's own answer to `time '...'`, or nullptr for its
// error. A day ends at 24:00:00, which 23:59:60 is as well; "25:00:00" was a time past it, "-1:00:00" one before midnight.
TEST(TypeConverterTemporalText, AClockReadsAsTheServerReadsIt) {
    const struct {
        const char *clock;
        const char *read;
    } clocks[] = {
        {"12:00:00.1234567", "12:00:00.123457"},
        {"12:00:00.1234565", "12:00:00.123456"}, // half way: the even one, as the server's double has it
        {"12:00:00.1234575", "12:00:00.123458"},
        {"12:00:00.9999999", "12:00:01"},
        {"23:59:59.9999999", "24:00:00"},
        {"12:00:00.", "12:00:00"},
        {"24:00:00", "24:00:00"},
        {"23:59:60", "24:00:00"},
        {"12:00:60.5", "12:01:00.500000"},
        {"1:2:3", "01:02:03"},
        {"24:00:01", nullptr},
        {"24:00:00.000001", nullptr},
        {"23:59:60.5", nullptr},
        {"12:00:61", nullptr},
        {"12:60:00", nullptr},
        {"25:00:00", nullptr},
        {"-1:00:00", nullptr},
    };
    for (const auto &c : clocks) {
        SCOPED_TRACE(c.clock);
        const std::string clock = c.clock, stamp = "2024-01-01 " + clock;
        if (c.read == nullptr) {
            EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_text(clock), error::client_error);
            EXPECT_THROW((void) TypeConverter<qb::time_of_day_tz>::from_text(clock + "+00"), error::client_error);
            EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_text(stamp), error::client_error);
            continue;
        }
        const auto time = TypeConverter<qb::time_of_day>::from_text(clock);
        EXPECT_EQ(time.to_string(), c.read);
        EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::from_text(clock + "+00").tod, time);
        EXPECT_EQ(TypeConverter<qb::wall_time>::from_text(stamp),
                  TypeConverter<qb::wall_time>::from_text("2024-01-01 00:00:00") + time.since_midnight());
    }
    // A sign inside is no time of ours: the server reads it as a zone, which a `time` drops.
    for (const char *clock : {"12:-1:00", "12:00:-1"})
        EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_text(clock), error::client_error) << clock;
    // There is no year 0 BC, nor one before it.
    for (const char *day : {"0000-01-01 BC", "-043-03-15 BC"})
        EXPECT_THROW((void) TypeConverter<qb::date>::from_text(day), error::client_error) << day;
}

// A wrong date separator ('/' instead of '-') fails the literal-'-' match in the field
// parser and throws the same error — a distinct path from the no-leading-digit "bad ts"
// case above. So does a field past what it counts, which no server writes.
TEST(TypeConverterTemporalText, TimestampWrongSeparatorThrows) {
    for (const char *text :
         {"2024/01/01 00:00:00", "2024-13-01 00:00:00", "2024-00-01 00:00:00", "2024-01-32 00:00:00", "2024-01-00 00:00:00",
          "2024-01-01 25:00:00", "2024-01-01 00:60:00", "2024-01-01 00:00:61", "2024-01-01 2147483647:00:00", "2024-03-1512:30:45"})
        EXPECT_THROW(TypeConverter<qb::wall_time>::from_text(text), error::client_error) << text;
}

// DATE far past, BCE, and the pre-1970 boundary round-trip (pure-integer UTC
// arithmetic — identical on all platforms, including Windows CRT divergence).
TEST(TypeConverterTemporalText, DateAndTimestampAcrossEpochBoundary) {
    for (const char *s : {"1969-12-31", "1900-01-01", "1858-11-17", "0001-01-01", "2000-01-01", "1970-01-01", "2099-12-31"}) {
        qb::date d = qb::date::parse(s).value();
        EXPECT_EQ(d.to_string(), s) << "DATE round-trip failed for " << s;
    }

    qb::wall_time ts;
    ASSERT_NO_THROW(ts = TypeConverter<qb::wall_time>::from_text("1969-07-20 20:17:40.000000"));
    EXPECT_NE(TypeConverter<qb::wall_time>::to_text(ts).find("1969-07-20 20:17:40"), std::string::npos);

    // A sub-second pre-1970 instant must borrow a second, not truncate toward zero.
    qb::wall_time ts2 = TypeConverter<qb::wall_time>::from_text("1955-11-05 06:15:00.500000");
    EXPECT_NE(TypeConverter<qb::wall_time>::to_text(ts2).find("1955-11-05 06:15:00.5"), std::string::npos);
    // Fixed expectations for the new modern-year formatting path. Calendar
    // arithmetic stays in qb; the broad old/new differential corpus is separate.
    for (const char *text : {"1970-01-01 00:00:00.000001+00", "2000-02-29 12:34:56.123456+00", "2100-03-01 00:00:00+00"}) {
        const auto value = TypeConverter<qb::wall_time>::from_text(text);
        EXPECT_EQ(TypeConverter<qb::wall_time>::to_text(value), text);
    }
}

// ----------------------------------------------------------------------------
// short/malformed span behavior: every temporal converter refuses a span of another width
// ----------------------------------------------------------------------------

TEST(TypeConverterTemporalBinary, MalformedShortSpanBehavior) {
    std::vector<byte> three(3, static_cast<byte>(0x00));

    EXPECT_THROW((void) TypeConverter<qb::date>::from_binary(three), error::client_error);
    EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_binary(three), error::client_error);
    EXPECT_THROW((void) TypeConverter<qb::time_of_day_tz>::from_binary(three), error::client_error);
    EXPECT_THROW((void) TypeConverter<qb::calendar_interval>::from_binary(three), error::client_error);
    // A longer one is another type's, unless it is the length and the value to_binary() writes: a timetz is no time.
    const auto timetz = hex_to_bytes("0000000c2a0b6f40ffffe3e0");
    EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_binary(timetz), error::client_error);
    EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_binary(timetz), std::runtime_error);

    // The lossy std::chrono::seconds interval converter throws on a short
    // span (neither 16 nor >= 20 bytes).
    EXPECT_THROW(TypeConverter<std::chrono::seconds>::from_binary(three), std::runtime_error);
    // wall_time (TIMESTAMP) likewise requires >= 8 bytes and rejects a short span.
    EXPECT_THROW(TypeConverter<qb::wall_time>::from_binary(three), std::runtime_error);
}

// ----------------------------------------------------------------------------
// Dates past the clock, and the infinities (Huly QB-1284)
//
// PostgreSQL holds 4714-11-24 BC to 294276-12-31, and two values that are no date. qb::wall_time holds what the C++ library's
// system_clock does: 1677 to 2262 with libstdc++, 30 000 years and more elsewhere. '9999-12-31' read as the year 1816 on Linux and
// was written back so. Each case asks the clock of the build which of the two answers it owes: the value, or an error.
// ----------------------------------------------------------------------------

namespace {

constexpr std::int64_t kEpochMicros = 946684800LL * 1000000LL;

/// `pg_usecs` as PostgreSQL sends it, eight bytes from the most significant one.
std::vector<byte>
timestamp_wire(std::int64_t pg_usecs) {
    const std::int64_t be = qb::endian::to_big_endian(pg_usecs);
    std::vector<byte>  wire(sizeof(be));
    std::memcpy(wire.data(), &be, sizeof(be));
    return wire;
}

std::vector<byte>
date_wire(std::int32_t pg_days) {
    const std::int32_t be = qb::endian::to_big_endian(pg_days);
    std::vector<byte>  wire(sizeof(be));
    std::memcpy(wire.data(), &be, sizeof(be));
    return wire;
}

std::vector<byte>
interval_wire(std::int32_t months, std::int32_t days, std::int64_t micros) {
    std::vector<byte> wire;
    TypeConverter<qb::calendar_interval>::to_binary(qb::calendar_interval{months, days, std::chrono::microseconds{micros}}, wire);
    return strip_prefix(std::move(wire));
}

/// Whether this build's clock holds the instant `pg_usecs` microseconds after 2000.
bool
clock_holds(std::int64_t pg_usecs) {
    using std::chrono::duration_cast;
    using std::chrono::microseconds;
    const std::int64_t first = duration_cast<microseconds>(qb::wall_time::min().time_since_epoch()).count();
    const std::int64_t last  = duration_cast<microseconds>(qb::wall_time::max().time_since_epoch()).count();
    // The first is so close to the int64's own end, where the clock counts microseconds, that 2000 cannot be taken from it.
    return (first >= std::numeric_limits<std::int64_t>::min() + kEpochMicros ? pg_usecs >= first - kEpochMicros : true)
           && pg_usecs <= last - kEpochMicros;
}

/// The words of the client_error `read` throws, or what it did instead.
template <typename Read>
std::string
refusal(Read read) {
    try {
        read();
    } catch (const error::client_error &e) {
        return e.what();
    } catch (const std::exception &e) {
        return std::string("another exception: ") + e.what();
    }
    return "no exception";
}

struct FarTimestamp {
    const char  *text;
    std::int64_t pg_usecs;
};

// What a PostgreSQL 16 sends for each, in both formats (SELECT x::timestamptz, timestamptz_send(x), TimeZone UTC).
const FarTimestamp kFarTimestamps[] = {
    {"9999-12-31 00:00:00+00", 252455529600000000LL},
    {"9999-12-31 23:59:59.999999+00", 252455615999999999LL},
    {"10000-01-01 00:00:00+00", 252455616000000000LL},
    {"2262-04-11 23:47:16.854775+00", 8276687236854775LL}, // the last microsecond of a clock of nanoseconds
    {"2262-04-11 23:47:16.854776+00", 8276687236854776LL},
    {"1677-09-21 00:12:43.145225+00", -10170056836854775LL}, // the first
    {"1677-09-21 00:12:43.145224+00", -10170056836854776LL},
    {"1677-09-21 00:12:43+00", -10170056837000000LL},
    {"0001-01-01 00:00:00+00", -63082281600000000LL},
    {"0001-12-31 23:59:59+00 BC", -63082281601000000LL},
    {"0044-03-15 12:00:00+00 BC", -64464465600000000LL},
    {"4714-11-24 00:00:00+00 BC", -211813488000000000LL},       // the first PostgreSQL holds
    {"294276-12-31 23:59:59.999999+00", 9223371331199999999LL}, // the last
    {"294247-01-10 04:00:54.775807+00", 9222425352054775807LL}, // the last microsecond of a clock of microseconds
    {"294247-01-10 04:00:54.775808+00", 9222425352054775808LL},
};

} // namespace

TEST(TypeConverterTemporalRange, ATimestampIsItselfOrAnErrorThatNamesIt) {
    for (const FarTimestamp &stamp : kFarTimestamps) {
        SCOPED_TRACE(stamp.text);
        const auto wire = timestamp_wire(stamp.pg_usecs);
        if (clock_holds(stamp.pg_usecs)) {
            const auto instant = TypeConverter<qb::wall_time>::from_binary(wire);
            EXPECT_EQ(qb::unix_micros(instant), stamp.pg_usecs + kEpochMicros);
            EXPECT_EQ(TypeConverter<qb::wall_time>::from_text(stamp.text), instant);
            EXPECT_EQ(TypeConverter<qb::wall_time>::to_text(instant), stamp.text);
            std::vector<byte> written;
            TypeConverter<qb::wall_time>::to_binary(instant, written);
            EXPECT_EQ(strip_prefix(written), wire);
        } else {
            for (const std::string &words :
                 {refusal([&] { (void) TypeConverter<qb::wall_time>::from_binary(wire); }),
                  refusal([&] { (void) TypeConverter<const qb::wall_time &>::from_binary(wire); }),
                  refusal([&] { (void) TypeConverter<qb::wall_time>::from_text(stamp.text); })}) {
                EXPECT_NE(words.find("'" + std::string(stamp.text) + "'"), std::string::npos) << words;
                EXPECT_NE(words.find("column::text"), std::string::npos) << words;
                EXPECT_NE(words.find("column::date"), std::string::npos) << words;
            }
        }
    }
}

TEST(TypeConverterTemporalRange, AnInfinityIsNoInstant) {
    const std::int64_t last = std::numeric_limits<std::int64_t>::max(), first = std::numeric_limits<std::int64_t>::min();
    for (const auto &[text, pg_usecs] : {FarTimestamp{"infinity", last}, FarTimestamp{"-infinity", first}}) {
        SCOPED_TRACE(text);
        const auto wire     = timestamp_wire(pg_usecs);
        auto       prefixed = hex_to_bytes("00000008");
        prefixed.insert(prefixed.end(), wire.begin(), wire.end());
        for (const std::string &words :
             {refusal([&] { (void) TypeConverter<qb::wall_time>::from_binary(wire); }),
              refusal([&] { (void) TypeConverter<qb::wall_time>::from_binary(prefixed); }),
              refusal([&] { (void) TypeConverter<std::optional<qb::wall_time>>::from_binary(wire); }),
              refusal([&] { (void) TypeConverter<qb::wall_time>::from_text(text); }),
              refusal([&] { (void) TypeConverter<std::optional<qb::wall_time>>::from_text(text); }), refusal([&, t = text] {
                  (void) TypeConverter<std::vector<std::optional<qb::wall_time>>>::from_text("{NULL,\"2000-01-01 00:00:00+00\","
                                                                                             + std::string(t) + "}");
              })}) {
            EXPECT_NE(words.find("'" + std::string(text) + "'"), std::string::npos) << words;
            EXPECT_NE(words.find("column::text"), std::string::npos) << words;
        }
        for (const std::string &words : {refusal([&] { (void) TypeConverter<qb::wall_time>::from_binary(wire); }), refusal([&, t = text] {
                                             (void) TypeConverter<qb::wall_time>::from_text(t);
                                         })})
            EXPECT_NE(words.find("is no instant"), std::string::npos) << words; // not one of another platform either
        // Next to the sentinel, a count no server sends, which is the instant it counts to or an error.
        const std::int64_t next = pg_usecs + (pg_usecs < 0 ? 1 : -1);
        if (clock_holds(next))
            EXPECT_EQ(qb::unix_micros(TypeConverter<qb::wall_time>::from_binary(timestamp_wire(next))), next + kEpochMicros);
        else
            EXPECT_NE(refusal([&] {
                          (void) TypeConverter<qb::wall_time>::from_binary(timestamp_wire(next));
                      }).find("is outside what a qb::wall_time holds"),
                      std::string::npos);
    }
    // Twelve octets hold a timestamp after its length, or something else.
    EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_binary(hex_to_bytes("0000000c0002b6b29f385180")), std::runtime_error);
}

// Every edge of the clock and of PostgreSQL's range, one unit of each scale on both sides of it.
TEST(TypeConverterTemporalRange, TheReadIsExactUpToTheLastInstantOfTheTwo) {
    const std::int64_t server_first = -211813488000000000LL, server_last = 9223371331200000000LL - 1;
    const std::int64_t clock_first = -10170056836854775LL, clock_last = 8276687236854775LL;
    std::size_t        read = 0, refused = 0;
    for (const std::int64_t edge :
         std::initializer_list<std::int64_t>{server_first, server_last, clock_first, clock_last, 9222425352054775807, 0, -kEpochMicros})
        for (const std::int64_t scale : std::initializer_list<std::int64_t>{1, 1000, 1000000, 86400000000})
            for (const std::int64_t step : std::initializer_list<std::int64_t>{-1, 0, 1}) {
                const std::int64_t pg_usecs = edge + step * scale;
                SCOPED_TRACE(pg_usecs);
                const auto wire = timestamp_wire(pg_usecs);
                if (clock_holds(pg_usecs)) {
                    ++read;
                    ASSERT_EQ(qb::unix_micros(TypeConverter<qb::wall_time>::from_binary(wire)), pg_usecs + kEpochMicros);
                } else {
                    ++refused;
                    ASSERT_THROW((void) TypeConverter<qb::wall_time>::from_binary(wire), error::client_error);
                }
            }
    EXPECT_GE(read, 40u); // 40 with a clock of nanoseconds, more with the others
    EXPECT_GE(refused, 12u);
    // 584 542 years are the microseconds an int64 comes round in: these years no server writes were ones of today's.
    for (const char *text :
         {"586542-06-01 00:00:00+00", "300000-01-01 00:00:00+00", "582542-06-01 00:00:00+00 BC",
          // and at the server's own ends, a time or a zone that crosses one, as the server refuses them
          "4714-11-24 01:00:00+02 BC", "4714-11-23 23:59:59.999999+00 BC", "294276-12-31 24:00:00+00", "294276-12-31 23:00:00-02"})
        EXPECT_NE(refusal([&] { (void) TypeConverter<qb::wall_time>::from_text(text); }).find("is outside what a qb::wall_time holds"),
                  std::string::npos)
            << text;
    if (clock_holds(server_first)) {
        EXPECT_EQ(TypeConverter<qb::wall_time>::to_text(TypeConverter<qb::wall_time>::from_text("4714-11-23 24:00:00+00 BC")),
                  "4714-11-24 00:00:00+00 BC");
        EXPECT_EQ(TypeConverter<qb::wall_time>::to_text(TypeConverter<qb::wall_time>::from_text("4714-11-23 23:00:00-02 BC")),
                  "4714-11-24 01:00:00+00 BC");
    }
}

TEST(TypeConverterTemporalRange, AnInstantWrittenIsReadAsItselfOrRefused) {
    using std::chrono::microseconds;
    // The first and the last microsecond the clock holds whole, and what is around them.
    const qb::wall_time last{std::chrono::floor<microseconds>(qb::wall_time::max())};
    const qb::wall_time first{std::chrono::ceil<microseconds>(qb::wall_time::min())};
    std::size_t         same = 0;
    for (const qb::wall_time instant :
         {first, first + microseconds(1), first + std::chrono::hours(24 * 365 * 40), qb::wall_time{}, last, last - microseconds(1),
          qb::wall_time{} - microseconds(1)}) {
        SCOPED_TRACE(qb::unix_micros(instant));
        std::vector<byte> written;
        try {
            TypeConverter<qb::wall_time>::to_binary(instant, written);
            EXPECT_EQ(TypeConverter<qb::wall_time>::from_binary(strip_prefix(written)), instant);
            ++same;
        } catch (const error::client_error &e) {
            // Before PostgreSQL's first date, or before its int64 (which writes nothing).
            EXPECT_NE(std::string(e.what()).find("4714-11-24 BC") == std::string::npos,
                      std::string(e.what()).find("is outside what") == std::string::npos)
                << e.what();
        }
        // The text of PostgreSQL's own dates; what is before them, it refuses as well.
        if (qb::unix_micros(instant) >= -211813488000000000LL + kEpochMicros) {
            EXPECT_EQ(TypeConverter<qb::wall_time>::from_text(TypeConverter<qb::wall_time>::to_text(instant)), instant);
        }
    }
    EXPECT_GE(same, 4u); // all seven where the clock lies within what PostgreSQL holds
}

TEST(TypeConverterTemporalRange, ADateOfTheYear9999IsReadOnEveryPlatform) {
    const struct {
        const char  *text;
        std::int32_t pg_days;
        const char  *iso; ///< qb::date's own spelling: astronomical years
    } dates[] = {
        {"9999-12-31", 2921939, "9999-12-31"},          {"10000-01-01", 2921940, "10000-01-01"},
        {"5874897-12-31", 2145031948, "5874897-12-31"}, // the last PostgreSQL holds
        {"0001-01-01", -730119, "0001-01-01"},          {"0001-12-31 BC", -730120, "0000-12-31"},
        {"0044-03-15 BC", -746117, "-043-03-15"},       {"4714-11-24 BC", -2451545, "-4713-11-24"}, // the first
    };
    for (const auto &c : dates) {
        SCOPED_TRACE(c.text);
        const auto day = TypeConverter<qb::date>::from_binary(date_wire(c.pg_days));
        EXPECT_EQ(day.to_string(), c.iso);
        EXPECT_EQ(day.days_since_epoch(), static_cast<std::int64_t>(c.pg_days) + 10957);
        EXPECT_EQ(TypeConverter<qb::date>::from_text(c.text), day);
        EXPECT_EQ(TypeConverter<qb::date>::to_text(day), c.text);
        std::vector<byte> written;
        TypeConverter<qb::date>::to_binary(day, written);
        EXPECT_EQ(strip_prefix(written), date_wire(c.pg_days));
        EXPECT_EQ(TypeConverter<std::optional<qb::date>>::from_text(c.text), day);
    }
}

TEST(TypeConverterTemporalRange, ADateOutsideTheDaysIsAnError) {
    for (const auto &[text, pg_days] :
         {std::pair{"infinity", std::numeric_limits<std::int32_t>::max()}, std::pair{"-infinity", std::numeric_limits<std::int32_t>::min()}}) {
        SCOPED_TRACE(text);
        for (const std::string &words :
             {refusal([&, d = pg_days] { (void) TypeConverter<qb::date>::from_binary(date_wire(d)); }),
              refusal([&, t = text] { (void) TypeConverter<qb::date>::from_text(t); })}) {
            EXPECT_NE(words.find("'" + std::string(text) + "'"), std::string::npos) << words;
            EXPECT_NE(words.find("column::text"), std::string::npos) << words;
        }
    }
    // The days of 1970 that an int32 counted from 2000 does not reach: refused, not sent as a day 11 million years later.
    std::vector<byte>  written;
    const std::int64_t minus_infinity = std::numeric_limits<std::int32_t>::min() + std::int64_t{10957};
    for (const std::int64_t day : {std::numeric_limits<std::int64_t>::min(), minus_infinity - 1, minus_infinity})
        EXPECT_THROW(TypeConverter<qb::date>::to_binary(qb::date::from_days_since_epoch(day), written), error::client_error) << day;
    EXPECT_TRUE(written.empty());
    TypeConverter<qb::date>::to_binary(qb::date::from_days_since_epoch(minus_infinity + 1), written);
    EXPECT_EQ(strip_prefix(written), date_wire(std::numeric_limits<std::int32_t>::min() + 1));
    // The binary form is an int32 of days, and the last 10,957 of them are past qb::date's own last day.
    constexpr std::int32_t last = std::numeric_limits<std::int32_t>::max() - 10957;
    EXPECT_EQ(TypeConverter<qb::date>::from_binary(date_wire(last)).days_since_epoch(), std::numeric_limits<std::int32_t>::max());
    EXPECT_THROW((void) TypeConverter<qb::date>::from_binary(date_wire(last + 1)), error::client_error);
    EXPECT_EQ(TypeConverter<qb::date>::from_binary(strip_prefix(written)).days_since_epoch(), minus_infinity + 1);
    // A year past the last of qb::date's: refused, not read as that last day.
    EXPECT_NE(refusal([] { (void) TypeConverter<qb::date>::from_text("6000000-01-01"); }).find("'6000000-01-01'"), std::string::npos);
    // Eight bytes are a timestamp's: half of one was read as a day.
    EXPECT_THROW((void) TypeConverter<qb::date>::from_binary(hex_to_bytes("0002b6b29f385180")), error::client_error);
}

TEST(TypeConverterTemporalRange, AnIntervalReadAsADurationIsItselfOrAnError) {
    using std::chrono::microseconds;
    using std::chrono::milliseconds;
    using std::chrono::nanoseconds;
    using std::chrono::seconds;
    // 300 years are 292 of nanoseconds and more: the cast gave a negative duration.
    EXPECT_NE(refusal([] { (void) TypeConverter<nanoseconds>::from_binary(interval_wire(12 * 300, 0, 0)); }).find("'3600 mons"),
              std::string::npos);
    EXPECT_EQ(TypeConverter<microseconds>::from_binary(interval_wire(12 * 300, 0, 0)), seconds(300LL * 31557600));
    EXPECT_EQ(TypeConverter<nanoseconds>::from_binary(interval_wire(12 * 200, 0, 1)), seconds(200LL * 31557600) + microseconds(1));
    // More microseconds than an int64: every target refuses, whatever it counts in.
    const auto longest = interval_wire(std::numeric_limits<std::int32_t>::max() - 1, 0, 0);
    EXPECT_THROW((void) TypeConverter<seconds>::from_binary(longest), error::client_error);
    EXPECT_THROW((void) TypeConverter<microseconds>::from_binary(longest), error::client_error);
    EXPECT_THROW((void) TypeConverter<std::chrono::duration<double>>::from_binary(longest), error::client_error);
    EXPECT_EQ(TypeConverter<qb::calendar_interval>::from_binary(longest).months, std::numeric_limits<std::int32_t>::max() - 1);
    // A target narrower than an int64.
    using short_seconds = std::chrono::duration<std::int16_t>;
    EXPECT_EQ(TypeConverter<short_seconds>::from_binary(interval_wire(0, 0, 32767000000LL)).count(), 32767);
    EXPECT_THROW((void) TypeConverter<short_seconds>::from_binary(interval_wire(0, 0, 32768000000LL)), error::client_error);
    // PostgreSQL 17's infinite intervals are no length; the calendar type keeps them, and writes them as the server does.
    using fields = std::numeric_limits<std::int32_t>;
    using wide   = std::numeric_limits<std::int64_t>;
    for (const auto &[wire, text] :
         {std::pair{interval_wire(fields::max(), fields::max(), wide::max()), "infinity"},
          std::pair{interval_wire(fields::min(), fields::min(), wide::min()), "-infinity"}}) {
        EXPECT_THROW((void) TypeConverter<seconds>::from_binary(wire), error::client_error) << text;
        EXPECT_THROW((void) TypeConverter<seconds>::from_text(text), error::client_error) << text;
        const auto        interval = TypeConverter<qb::calendar_interval>::from_binary(wire);
        std::vector<byte> written;
        TypeConverter<qb::calendar_interval>::to_binary(interval, written);
        EXPECT_EQ(strip_prefix(written), wire) << text;
        EXPECT_EQ(TypeConverter<qb::calendar_interval>::to_text(interval), text);
    }
    // Written: seconds hold more than PostgreSQL's microseconds do.
    std::vector<byte> written;
    EXPECT_THROW(TypeConverter<seconds>::to_binary(seconds::max(), written), error::client_error);
    EXPECT_THROW(TypeConverter<seconds>::to_binary(seconds::min(), written), error::client_error);
    EXPECT_THROW(TypeConverter<milliseconds>::to_binary(milliseconds(wide::max() / 1000 + 1), written), error::client_error);
    EXPECT_THROW(TypeConverter<std::chrono::duration<double>>::to_binary(std::chrono::duration<double>(1e300), written), error::client_error);
    using hours = std::chrono::duration<std::int64_t, std::ratio<3600>>;
    EXPECT_THROW((void) TypeConverter<hours>::to_text(hours::max()), error::client_error);
    EXPECT_TRUE(written.empty());
    TypeConverter<milliseconds>::to_binary(milliseconds(wide::max() / 1000), written);
    EXPECT_EQ(TypeConverter<milliseconds>::from_binary(written), milliseconds(wide::max() / 1000));
    EXPECT_THROW((void) TypeConverter<nanoseconds>::from_text("9223372037 seconds"), error::client_error);
    EXPECT_EQ(TypeConverter<nanoseconds>::from_text("9223372036 seconds"), seconds(9223372036));
}

TEST(TypeConverterTemporalRange, AZoneOffsetPastTheInt32IsAnError) {
    const auto at = [](std::int64_t offset) {
        return qb::time_of_day_tz{qb::time_of_day{}, std::chrono::seconds{offset}};
    };
    std::vector<byte>  written;
    const std::int64_t past = std::int64_t{1} << 31;
    for (const std::int64_t offset : std::initializer_list<std::int64_t>{INT64_MAX, INT64_MIN, past, -past, -past - 1})
        EXPECT_THROW(TypeConverter<qb::time_of_day_tz>::to_binary(at(offset), written), error::client_error) << offset;
    EXPECT_TRUE(written.empty());
    // The wire's own int32 has one more on the west side.
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::from_binary(hex_to_bytes("000000000000000080000000")).offset.count(), 1LL << 31);
}

namespace {

template <typename Duration>
void
check_interval_duration(const std::vector<byte> &wire, const std::string &text) {
    using converter = TypeConverter<Duration>;
    std::optional<Duration> expected;
    try {
        expected = converter::from_binary(wire);
    } catch (std::exception const &e) {
        EXPECT_EQ(refusal([&] { (void) converter::from_text(text); }), e.what());
        return;
    }
    EXPECT_NO_THROW(EXPECT_EQ(converter::from_text(text), *expected));
}

void
check_interval_text(std::int32_t months, std::int32_t days, std::int64_t micros, const std::string &text) {
    SCOPED_TRACE(text);
    using calendar   = TypeConverter<qb::calendar_interval>;
    const auto wire  = interval_wire(months, days, micros);
    const auto value = calendar::from_binary(wire);
    EXPECT_NO_THROW(EXPECT_EQ(calendar::from_text(text), value));
    EXPECT_NO_THROW(EXPECT_EQ(calendar::from_text(calendar::to_text(value)), value));
    check_interval_duration<std::chrono::microseconds>(wire, text);
    check_interval_duration<std::chrono::seconds>(wire, text);
    check_interval_duration<std::chrono::nanoseconds>(wire, text);
    check_interval_duration<std::chrono::duration<std::int16_t>>(wire, text);
}

} // namespace

TEST(TypeConverterTemporalText, PostgresIntervalsMatchBinary) {
    for (const auto &row : qb::pg::test::interval_texts)
        check_interval_text(row.months, row.days, row.micros, row.postgres);
    check_interval_text(0, 0, INT64_MIN, "-2562047788:00:54.775808");
    check_interval_text(INT32_MIN, INT32_MIN, 1, "-178956970 years -8 mons -2147483648 days +00:00:00.000001");
    check_interval_text(INT32_MAX, -1, 0, "178956970 years 7 mons -1 days");
    check_interval_text(INT32_MIN, INT32_MIN, INT64_MIN, "-infinity");
    check_interval_text(INT32_MAX, INT32_MAX, INT64_MAX, "infinity");
    check_interval_text(0, -1, 1000000, "-1 days +00:00:01");
    check_interval_text(0, 0, -90000000, "-90 seconds");
    check_interval_text(0, 0, 90000000, "90");
}

TEST(TypeConverterTemporalText, OtherIntervalStyles) {
    const auto refused = [](const char *style, const char *text) {
        SCOPED_TRACE(text);
        const auto check = [=](const std::string &message) {
            EXPECT_NE(message.find(style), std::string::npos) << message;
            EXPECT_NE(message.find("SET IntervalStyle = postgres"), std::string::npos) << message;
        };
        check(refusal([=] { (void) TypeConverter<qb::calendar_interval>::from_text(text); }));
        check(refusal([=] { (void) TypeConverter<std::chrono::seconds>::from_text(text); }));
    };
    for (const auto &row : qb::pg::test::interval_texts) {
        // The 3.3.0 fallback of zero gave the right duration for these spellings.
        if (!row.months && !row.days && !row.micros) {
            check_interval_text(0, 0, 0, row.iso_8601);
            check_interval_text(0, 0, 0, row.postgres_verbose);
        } else {
            refused("iso_8601", row.iso_8601);
            refused("postgres_verbose", row.postgres_verbose);
        }
        if (row.months || row.days)
            refused("sql_standard", row.sql_standard);
        else
            check_interval_text(0, 0, row.micros, row.sql_standard);
    }
}

TEST(TypeConverterTemporalText, IntervalSyntaxAndFieldLimits) {
    for (const char *text :
         {"garbage",
          "",
          "90 secondsX",
          "+-3",
          "--1 day",
          "1 day ",
          "1 day 2 days",
          "2 mons 1 year",
          "1 day 1",
          "1 year 2",
          "1 monx",
          "02:30",
          "1:60:00",
          "1:00:60",
          "1:00:00.",
          "1:00:00.0000001",
          "1:00:00.5x",
          "1:00:00x",
          "1::00",
          "1:0x:00",
          "2147483648 days",
          "-2147483649 mons",
          "178956970 years 8 mons",
          "-178956970 years -9 mons",
          "9223372036854775807 years",
          "2562047788:00:54.775808",
          "-2562047788:00:54.775809",
          "99999999999999999999:00:00",
          "9223372036854775808 seconds"}) {
        EXPECT_THROW((void) TypeConverter<qb::calendar_interval>::from_text(text), error::client_error) << text;
        EXPECT_THROW((void) TypeConverter<std::chrono::seconds>::from_text(text), error::client_error) << text;
    }
    using seconds = TypeConverter<std::chrono::seconds>;
    EXPECT_EQ(seconds::from_text(" +42 seconds").count(), 42);
    EXPECT_EQ(seconds::from_text(seconds::to_text(std::chrono::seconds::min())), std::chrono::seconds::min());
    EXPECT_THROW((void) TypeConverter<qb::calendar_interval>::from_text("9223372036855 seconds"), error::client_error);
}

TEST(TypeConverterTemporalText, TheLongestIntervalsAreSpans) {
    using micros         = TypeConverter<std::chrono::microseconds>;
    constexpr auto last  = std::chrono::microseconds::max();
    constexpr auto first = std::chrono::microseconds::min();
    EXPECT_EQ(micros::from_binary(interval_wire(0, 0, INT64_MAX)), last);
    EXPECT_EQ(micros::from_binary(interval_wire(0, 0, INT64_MIN)), first);
    EXPECT_EQ(micros::from_text("2562047788:00:54.775807"), last);
    EXPECT_EQ(micros::from_text("-2562047788:00:54.775808"), first);
    EXPECT_EQ(micros::from_binary(interval_wire(0, 1, INT64_MAX - 86400000000)), last);
    EXPECT_EQ(micros::from_binary(interval_wire(0, -1, INT64_MIN + 86400000000)), first);
    // std::chrono::hours counts in an int with Microsoft's library: these hold the count everywhere.
    using hours = std::chrono::duration<std::int64_t, std::ratio<3600>>;
    EXPECT_EQ(TypeConverter<hours>::from_binary(interval_wire(0, 0, INT64_MAX)).count(), 2562047788);
    if constexpr (sizeof(std::chrono::hours::rep) == 4) {
        EXPECT_THROW((void) TypeConverter<std::chrono::hours>::from_binary(interval_wire(0, 0, INT64_MAX)), error::client_error);
    }
    // One microsecond past them, and the infinities, are none.
    EXPECT_THROW((void) micros::from_binary(interval_wire(0, 1, INT64_MAX - 86400000000 + 1)), error::client_error);
    EXPECT_THROW((void) micros::from_binary(interval_wire(0, -1, INT64_MIN + 86400000000 - 1)), error::client_error);
    EXPECT_THROW((void) micros::from_binary(interval_wire(INT32_MAX, INT32_MAX, INT64_MAX)), error::client_error);
    EXPECT_THROW((void) micros::from_binary(interval_wire(INT32_MIN, INT32_MIN, INT64_MIN)), error::client_error);
    EXPECT_THROW((void) micros::from_binary(interval_wire(INT32_MAX, 0, INT64_MIN)), error::client_error);
}

TEST(TypeConverterTemporalText, AMonthBeforeTheYearIsNoYear) {
    using date = TypeConverter<qb::date>;
    // DateStyle = 'Postgres': the 11th of December, or the 12th of November, of the year 30.
    for (const char *text : {"12-11-0030", "12-11-0030 BC", "1-2-0003", "24-12-2026"}) {
        EXPECT_THROW((void) date::from_text(text), error::client_error) << text;
        EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_text(std::string(text) + " 14:00:00"), error::client_error) << text;
    }
    EXPECT_EQ(date::from_text("0012-11-30").to_string(), "0012-11-30");
    EXPECT_EQ(date::from_text("999-01-02").to_string(), "0999-01-02");
    EXPECT_EQ(date::from_text(" 0030-12-11").to_string(), "0030-12-11");
}

TEST(TypeConverterTemporalText, AZoneWithoutItsColonIsNoHour) {
    for (const char *zone : {"+0100", "-0530", "+0015", "+010000", "+100"}) {
        EXPECT_THROW((void) TypeConverter<qb::wall_time>::from_text(std::string("2024-12-24 14:00:00") + zone), error::client_error) << zone;
        EXPECT_THROW((void) TypeConverter<qb::time_of_day_tz>::from_text(std::string("14:30:45") + zone), error::client_error) << zone;
    }
    for (const char *zone : {"+01", "+1", "+1:00", "+01:00", "+01:00:00", "+1:0"})
        EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::from_text(std::string("14:30:45") + zone).offset.count(), 3600) << zone;
}

TEST(TypeConverterTemporalText, TheBlanksOfACharColumnArePassedOver) {
    const std::string blanks(11, ' ');
    using wall = TypeConverter<qb::wall_time>;
    for (const char *text : {"2024-12-24 14:00:00", "2024-12-24 14:00:00.5+02", "2024-12-24 14:00:00 UTC", "0044-03-15 14:00:00 BC"})
        EXPECT_EQ(refusal([&] { EXPECT_EQ(wall::from_text(text + blanks), wall::from_text(text)); }),
                  refusal([&] { (void) wall::from_text(text); }))
            << text;
    EXPECT_EQ(TypeConverter<qb::time_of_day>::from_text("14:30:45" + blanks), TypeConverter<qb::time_of_day>::from_text("14:30:45"));
    EXPECT_EQ(TypeConverter<qb::time_of_day_tz>::from_text("14:30:45+02" + blanks),
              TypeConverter<qb::time_of_day_tz>::from_text("14:30:45+02"));
    for (const std::string &text : {std::string("garbage "), blanks, std::string("14:30:45 PM  ")})
        EXPECT_THROW((void) TypeConverter<qb::time_of_day>::from_text(text), error::client_error) << text;
}

// A text that is not the default style's is refused with the way out, whatever it begins with: no first field announces the
// sql_standard text PostgreSQL 14 writes for the smallest count of days, read from a 14.25 server.
TEST(TypeConverterTemporalText, AnUnreadableIntervalNamesTheWayOut) {
    const auto check = [](const std::string &message) {
        EXPECT_NE(message.find("Cannot parse interval from text"), std::string::npos) << message;
        EXPECT_NE(message.find("SET IntervalStyle = postgres"), std::string::npos) << message;
    };
    for (const char *text : {"--2147483648 0:00:00", "garbage", "1 day 2 days"}) {
        SCOPED_TRACE(text);
        check(refusal([=] { (void) TypeConverter<qb::calendar_interval>::from_text(text); }));
        check(refusal([=] { (void) TypeConverter<std::chrono::seconds>::from_text(text); }));
    }
}
