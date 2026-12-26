/**
 * @file typeconverter-scalar.cpp
 * @brief Unit tests for the scalar TypeConverter<T> codecs (bool / int family /
 *        float / double / std::string / bytea / UUID).
 *
 * Pure logic, no daemon, no event loop. Every assertion is anchored to PostgreSQL
 * `*_send()` ground truth (big-endian wire bytes) or to exact text spellings — never
 * to a buffer the test itself byte-swapped. Split out of the legacy monolith
 * `test-data-types.cpp` (scalar half).
 *
 * Contract reminders (verified against type_converter.h / .cpp):
 *  - to_binary appends [int32 big-endian length][value bytes].
 *  - from_binary receives the VALUE bytes only (no length prefix); to round-trip,
 *    slice off the leading 4 bytes.
 *  - byte == char; smallint=int16, integer=int32, bigint=int64.
 *  - generic from_text<int family/float/double> throws qb::pg::error::client_error
 *    on garbage; the generic from_binary integer-overflow path throws std::runtime_error.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <bit>
#include <charconv>
#include <cstdlib>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "../../shared/pg_wire_ground_truth.hpp"
#include <qbm/pgsql/pgsql.h>

using namespace qb::pg;
using namespace qb::pg::detail;
using qb::pg::test::hex_to_bytes;

// ----------------------------------------------------------------------------
// to_text spellings
// ----------------------------------------------------------------------------

// bool ("t"/"f") and the exact integer text spellings.
TEST(TypeConverterScalarToText, BoolAndIntegerSpellings) {
    EXPECT_EQ(TypeConverter<bool>::to_text(true), "t");
    EXPECT_EQ(TypeConverter<bool>::to_text(false), "f");

    EXPECT_EQ(TypeConverter<smallint>::to_text(static_cast<smallint>(100)), "100");
    EXPECT_EQ(TypeConverter<smallint>::to_text(static_cast<smallint>(-32768)), "-32768");
    EXPECT_EQ(TypeConverter<integer>::to_text(2147483647), "2147483647");
    EXPECT_EQ(TypeConverter<integer>::to_text(-2147483648), "-2147483648");
    EXPECT_EQ(TypeConverter<bigint>::to_text(static_cast<bigint>(9223372036854775807LL)), "9223372036854775807");
    EXPECT_EQ(TypeConverter<bigint>::to_text(static_cast<bigint>(-1)), "-1");
}

// float/double special values (exact PostgreSQL spellings).
TEST(TypeConverterScalarToText, FloatDoubleSpecialValues) {
    EXPECT_EQ(TypeConverter<float>::to_text(std::numeric_limits<float>::quiet_NaN()), "NaN");
    EXPECT_EQ(TypeConverter<float>::to_text(std::numeric_limits<float>::infinity()), "Infinity");
    EXPECT_EQ(TypeConverter<float>::to_text(-std::numeric_limits<float>::infinity()), "-Infinity");

    EXPECT_EQ(TypeConverter<double>::to_text(std::numeric_limits<double>::quiet_NaN()), "NaN");
    EXPECT_EQ(TypeConverter<double>::to_text(std::numeric_limits<double>::infinity()), "Infinity");
    EXPECT_EQ(TypeConverter<double>::to_text(-std::numeric_limits<double>::infinity()), "-Infinity");

    // Normal values use std::to_chars: the SHORTEST round-trip-exact decimal, no fixed
    // 6-digit truncation and no trailing-zero padding.
    EXPECT_EQ(TypeConverter<double>::to_text(1.5), "1.5");
    EXPECT_EQ(TypeConverter<float>::to_text(2.25f), "2.25");
    EXPECT_EQ(TypeConverter<double>::to_text(0.0), "0");
    EXPECT_EQ(TypeConverter<double>::to_text(-42.0), "-42");
    // Precision that std::to_string ("%f", 6 decimals) would have destroyed.
    EXPECT_EQ(TypeConverter<double>::to_text(1234.56789012345), "1234.56789012345");
    EXPECT_EQ(TypeConverter<double>::to_text(1e-9), "1e-09");
    // to_text -> from_text is exact for an awkward value.
    const double awkward = 0.1 + 0.2; // 0.30000000000000004
    EXPECT_EQ(TypeConverter<double>::from_text(TypeConverter<double>::to_text(awkward)), awkward);
}

TEST(TypeConverterScalarToText, PostgreSQLFloatText) {
    // Input literals and output from PostgreSQL 18.7 with default extra_float_digits.
    const std::pair<const char *, const char *> float8[] = {
        {"0", "0"},
        {"-0", "-0"},
        {"1", "1"},
        {"-1", "-1"},
        {"0.1", "0.1"},
        {"0.5", "0.5"},
        {"1.5", "1.5"},
        {"-42", "-42"},
        {"100", "100"},
        {"99999", "99999"},
        {"100000", "100000"},
        {"123456", "123456"},
        {"1000000", "1000000"},
        {"1e14", "100000000000000"},
        {"999999999999999", "999999999999999"},
        {"1e15", "1e+15"},
        {"1234567890123456", "1.234567890123456e+15"},
        {"123456789012345678", "1.2345678901234568e+17"},
        {"9007199254740993", "9.007199254740992e+15"},
        {"1e22", "1e+22"},
        {"1e100", "1e+100"},
        {"1.7976931348623157e308", "1.7976931348623157e+308"},
        {"0.001", "0.001"},
        {"0.0001", "0.0001"},
        {"0.00012345", "0.00012345"},
        {"0.0001234", "0.0001234"},
        {"0.00001", "1e-05"},
        {"9.9999e-5", "9.9999e-05"},
        {"2.5e-5", "2.5e-05"},
        {"1e-9", "1e-09"},
        {"5e-324", "5e-324"},
        {"2.2250738585072014e-308", "2.2250738585072014e-308"},
        {"0.30000000000000004", "0.30000000000000004"},
        {"0.3333333333333333", "0.3333333333333333"},
        {"1234.56789012345", "1234.56789012345"},
        {"9.999e14", "999900000000000"},
        {"99999999999999.9", "99999999999999.9"},
        {"NaN", "NaN"},
        {"Infinity", "Infinity"},
        {"-Infinity", "-Infinity"},
    };
    for (auto [input, expected] : float8)
        EXPECT_EQ(TypeConverter<double>::to_text(TypeConverter<double>::from_text(input)), expected) << input;
    const std::pair<const char *, const char *> float4[] = {
        {"0", "0"},
        {"-0", "-0"},
        {"1", "1"},
        {"0.1", "0.1"},
        {"1.5", "1.5"},
        {"2.25", "2.25"},
        {"99999", "99999"},
        {"100000", "100000"},
        {"123456.7", "123456.7"},
        {"999999", "999999"},
        {"1000000", "1e+06"},
        {"1234567", "1.234567e+06"},
        {"16777216", "1.6777216e+07"},
        {"3.4028235e38", "3.4028235e+38"},
        {"1e-45", "1e-45"},
        {"1.17549435e-38", "1.1754944e-38"},
        {"0.001", "0.001"},
        {"0.0001", "0.0001"},
        {"0.00012345", "0.00012345"},
        {"0.00001", "1e-05"},
        {"1e5", "100000"},
        {"1e6", "1e+06"},
        {"NaN", "NaN"},
        {"Infinity", "Infinity"},
        {"-Infinity", "-Infinity"},
    };
    for (auto [input, expected] : float4)
        EXPECT_EQ(TypeConverter<float>::to_text(TypeConverter<float>::from_text(input)), expected) << input;
}

TEST(TypeConverterScalarToText, LongDoubleText) {
    // The standalone converter has no PostgreSQL float mapping for long double.
    EXPECT_EQ(TypeConverter<long double>::to_text(1.L), "1");
    EXPECT_EQ(TypeConverter<long double>::to_text(1e23L), "1e+23");
}

TEST(TypeConverterScalarToText, FirstHalfwayFloatText) {
    // The first value of each type for which the shortest decimal is a tie (PostgreSQL 18.7).
    EXPECT_EQ(TypeConverter<float>::to_text(33554448.0f), "3.3554448e+07");
    EXPECT_EQ(TypeConverter<double>::to_text(18014398509481992.0), "1.8014398509481992e+16");
}

TEST(TypeConverterScalarToText, PostgreSQLFloatTextBetweenNeighbours) {
    // PostgreSQL does not write the decimal exactly halfway between a value and a neighbour, which
    // the standard shortest form takes when the value's last bit is even. Input literals and output
    // from PostgreSQL 18.7 and 14.25 with default extra_float_digits.
    const std::pair<const char *, const char *> float8[] = {
        {"1e23", "9.999999999999999e+22"}, // the lower neighbour takes the tie
        {"1.0000000000000001e23", "1.0000000000000001e+23"},
        {"5e22", "4.9999999999999996e+22"},
        {"7e22", "7.0000000000000004e+22"},
        {"30408850256762830", "3.0408850256762832e+16"},
        {"30408850256762828", "3.0408850256762828e+16"},
        {"18014398509481990", "1.8014398509481992e+16"},
        {"18014398509481986", "1.8014398509481984e+16"},
        {"3.4994516702835768e+16", "3.4994516702835768e+16"},
        {"6.1376200516479456e+16", "6.1376200516479456e+16"},
        {"-3.0408850256762832e+16", "-3.0408850256762832e+16"},
        {"9007199254740993", "9.007199254740992e+15"}, // below 2^54 the halfway point is no shorter than the value
        {"1e22", "1e+22"},                             // exact, and so no halfway point
        {"2e22", "2e+22"},
        {"1e24", "1e+24"}, // not exact, and not halfway either
    };
    for (auto [input, expected] : float8)
        EXPECT_EQ(TypeConverter<double>::to_text(TypeConverter<double>::from_text(input)), expected) << input;

    const std::pair<const char *, const char *> float4[] = {
        {"3e10", "3.0000001e+10"},
        {"35892190", "3.5892192e+07"},
        {"35892188", "3.5892188e+07"},
        {"3.7068072e+07", "3.7068072e+07"},
        {"4.6451528e+07", "4.6451528e+07"},
        {"1.02329296e+08", "1.02329296e+08"},
        {"1.4825181e+08", "1.4825181e+08"},
        {"2.1827299e+08", "2.1827299e+08"},
        {"9.9311603e+08", "9.9311603e+08"},
        {"9.5060476e+10", "9.5060476e+10"},
        {"-9.5060476e+10", "-9.5060476e+10"},
        {"1e10", "1e+10"},
        {"2e10", "2e+10"},
    };
    for (auto [input, expected] : float4)
        EXPECT_EQ(TypeConverter<float>::to_text(TypeConverter<float>::from_text(input)), expected) << input;

    // The question itself. 1e23 lies halfway between its two neighbours; 1e22 is a float8.
    using qb::pg::detail::pg_float_text_is_halfway;
    EXPECT_FALSE(pg_float_text_is_halfway(0x1.8p117, 0, 0));
    EXPECT_FALSE(pg_float_text_is_halfway(std::numeric_limits<double>::infinity(), 1, 0));
    EXPECT_FALSE(pg_float_text_is_halfway(1e23, 2, std::numeric_limits<int>::max()));
    EXPECT_TRUE(pg_float_text_is_halfway(9.999999999999999e22, 1, 23));
    EXPECT_TRUE(pg_float_text_is_halfway(1.0000000000000001e23, 1, 23));
    EXPECT_FALSE(pg_float_text_is_halfway(1.0000000000000003e23, 1, 23));
    EXPECT_FALSE(pg_float_text_is_halfway(1e22, 1, 22));
    EXPECT_TRUE(pg_float_text_is_halfway(30408850256762832.0, 3040885025676283, 1));
    EXPECT_TRUE(pg_float_text_is_halfway(30408850256762828.0, 3040885025676283, 1));
    EXPECT_FALSE(pg_float_text_is_halfway(30408850256762836.0, 3040885025676283, 1));
    EXPECT_TRUE(pg_float_text_is_halfway(35892192.0f, 3589219, 1));
    EXPECT_TRUE(pg_float_text_is_halfway(35892188.0f, 3589219, 1));
    EXPECT_FALSE(pg_float_text_is_halfway(35892196.0f, 3589219, 1));
    // 33554430 is the float4 just below 2^25, where the values stand two apart: halfway between no two.
    EXPECT_FALSE(pg_float_text_is_halfway(33554432.0f, 3355443, 1));
    EXPECT_FALSE(pg_float_text_is_halfway(33554428.0f, 3355443, 1));

    // The same text as an array element, which is the door results.json() and array parameters take.
    EXPECT_EQ(TypeConverter<std::vector<double>>::to_text({1e23, 5e22, 1e22}), "{9.999999999999999e+22,4.9999999999999996e+22,1e+22}");
    EXPECT_EQ(TypeConverter<std::vector<float>>::to_text({3e10f, 1e10f}), "{3.0000001e+10,1e+10}");
}

TEST(TypeConverterScalarToText, FloatArrayParameters) {
    EXPECT_EQ(TypeConverter<std::vector<float>>::to_text({100000.0f, 0.0001f, 1234567.0f}), "{100000,0.0001,1.234567e+06}");
    EXPECT_EQ(TypeConverter<std::vector<double>>::to_text({-0.0, 0.0001, 1e15, 0.30000000000000004}), "{-0,0.0001,1e+15,0.30000000000000004}");
}

// Give strtof or strtod the positive decimal moved up and down by one unit in the 41st
// extra place of its significand. For 1e+23 the change in value is 1e-18 either way.
// A decimal exactly halfway between two neighbours fails to read back on one side.
template <typename T>
static bool
reads_as_with_room(const std::string &scientific, T value) {
    const auto  e        = scientific.find('e');
    std::string up       = scientific.substr(0, e);
    const auto  exponent = scientific.substr(e);
    if (up.size() == 1)
        up += '.';
    std::string down = up;
    for (auto i = down.size(); i-- > 0;) { // one unit of the last digit less, borrowing through zeros
        if (down[i] == '.')
            continue;
        if (down[i] != '0') {
            --down[i];
            break;
        }
        down[i] = '9';
    }
    up += std::string(40, '0') + '1' + exponent;
    down += std::string(41, '9') + exponent;
    const auto read = [](const std::string &text) {
        return std::is_same_v<T, float> ? static_cast<T>(std::strtof(text.c_str(), nullptr))
                                        : static_cast<T>(std::strtod(text.c_str(), nullptr));
    };
    return read(up) == value && read(down) == value;
}

template <typename T>
static std::string
interior_float_text(T value) {
    // A winning halfway point requires an integer value. Halve large integers exactly until
    // they fit, then undo the halvings in decimal so even the low digits of 1e23 survive.
    T   integer = value;
    int shifts  = 0;
    while (integer >= 0x1p63) {
        integer /= 2;
        ++shifts;
    }
    auto digits = std::to_string(static_cast<std::uint64_t>(integer));
    for (int i = 0; i < shifts; ++i) {
        int carry = 0;
        for (auto j = digits.size(); j-- > 0;) {
            const int twice = 2 * (digits[j] - '0') + carry;
            digits[j]       = static_cast<char>('0' + twice % 10);
            carry           = twice / 10;
        }
        if (carry)
            digits.insert(0, 1, '1');
    }

    // At each length the discarded digits choose the closer of the two adjacent decimals.
    // On an exact tie take the even one. The C reader still decides whether it fits.
    std::uint64_t prefix = 0;
    for (std::size_t n = 1; n <= digits.size() && n <= std::numeric_limits<T>::max_digits10; ++n) {
        prefix  = prefix * 10 + static_cast<unsigned>(digits[n - 1] - '0');
        bool up = false;
        if (n < digits.size()) {
            const bool more = digits.find_first_not_of('0', n + 1) != std::string::npos;
            up              = digits[n] > '5' || (digits[n] == '5' && (more || prefix % 2));
        }
        auto       text = std::to_string(prefix + up);
        const auto exp  = digits.size() - n + text.size() - 1;
        if (text.size() > 1)
            text.insert(1, 1, '.');
        text += exp < 10 ? "e+0" : "e+";
        text += std::to_string(exp);
        if (reads_as_with_room(text, value))
            return text;
    }
    throw std::logic_error("no interior decimal for " + digits);
}

template <typename T>
static std::string
expected_float_text(T value) {
    if (std::isnan(value))
        return "NaN";
    if (std::isinf(value))
        return value < 0 ? "-Infinity" : "Infinity";
    if (value == 0)
        return std::signbit(value) ? "-0" : "0";
    if (value < 0) {
        auto text = expected_float_text(-value);
        text.insert(0, 1, '-');
        return text;
    }

    char              buf[32];
    const auto        result = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::scientific);
    const std::string scientific(buf, result.ptr);
    if (!reads_as_with_room(scientific, value))
        return interior_float_text(value);

    // Read the exponent of the shortest scientific decimal. Inside the plain range,
    // place the point among its significant digits, padding either end as needed.
    const auto e        = scientific.find('e');
    int        exponent = 0;
    std::from_chars(buf + e + 2, result.ptr, exponent);
    if (scientific[e + 1] == '-')
        exponent = -exponent;
    if (exponent < -4 || exponent > (std::is_same_v<T, float> ? 5 : 14))
        return scientific;

    std::string digits = scientific.substr(0, e);
    if (digits.size() > 1)
        digits.erase(1, 1);
    if (exponent < 0)
        return "0." + std::string(static_cast<std::size_t>(-1 - exponent), '0') + digits;
    const auto point = static_cast<std::size_t>(exponent + 1);
    if (point < digits.size())
        digits.insert(point, 1, '.');
    else
        digits.resize(point, '0');
    return digits;
}

template <typename T>
static void
check_float_text() {
    using Converter  = TypeConverter<T>;
    using Limits     = std::numeric_limits<T>;
    using Bits       = std::conditional_t<std::is_same_v<T, float>, std::uint32_t, std::uint64_t>;
    const auto check = [](T value) {
        const auto text = Converter::to_text(value);
        ASSERT_EQ(text, expected_float_text(value)) << std::bit_cast<Bits>(value);
        if (std::isfinite(value)) {
            ASSERT_EQ(std::bit_cast<Bits>(Converter::from_text(text)), std::bit_cast<Bits>(value)) << text;
        }
    };
    for (T value : {T(0), Limits::denorm_min(), std::nextafter(Limits::min(), T(0)), Limits::min(), Limits::max()}) {
        ASSERT_NO_FATAL_FAILURE(check(value));
        ASSERT_NO_FATAL_FAILURE(check(-value));
    }
    // Use decimal input to avoid accumulated multiplication error. Include both
    // neighbours of every power, in particular each change in notation.
    for (int e = std::is_same_v<T, float> ? -45 : -323; e <= Limits::max_exponent10; ++e) {
        const T power = Converter::from_text("1e" + std::to_string(e));
        for (T value : {std::nextafter(power, T(0)), power, std::nextafter(power, Limits::infinity())}) {
            ASSERT_NO_FATAL_FAILURE(check(value));
            ASSERT_NO_FATAL_FAILURE(check(-value));
        }
    }
    // The gaps on either side of a power of two are equal through the minimum normal.
    // Above it the lower neighbour is half as far away. Zero was checked separately.
    for (int e = Limits::min_exponent - Limits::digits; e < Limits::max_exponent; ++e) {
        const T power = std::ldexp(T(1), e);
        for (T value : {std::nextafter(power, T(0)), power, std::nextafter(power, Limits::infinity())}) {
            if (value != 0) {
                ASSERT_NO_FATAL_FAILURE(check(value));
            }
        }
    }
    std::mt19937_64 random(0xbadc0ffeeULL);
    for (int i = 0; i < 1'000'000; ++i)
        ASSERT_NO_FATAL_FAILURE(check(std::bit_cast<T>(static_cast<Bits>(random()))));
}

TEST(TypeConverterScalarToText, Float4LayoutAndRoundTrip) {
    check_float_text<float>();
}

TEST(TypeConverterScalarToText, Float8LayoutAndRoundTrip) {
    check_float_text<double>();
}

// bytea hex ("\\x...") and UUID canonical form.
TEST(TypeConverterScalarToText, ByteaHexAndUuidCanonical) {
    std::vector<byte> bytes{static_cast<byte>(0xDE), static_cast<byte>(0xAD), static_cast<byte>(0xBE), static_cast<byte>(0xEF)};
    EXPECT_EQ(TypeConverter<std::vector<byte>>::to_text(bytes), "\\xdeadbeef");
    EXPECT_EQ(TypeConverter<std::vector<byte>>::to_text(std::vector<byte>{}), "\\x");

    const std::string canon = "550e8400-e29b-41d4-a716-446655440000";
    qb::uuid          u     = qb::uuid::from_string(canon).value();
    EXPECT_EQ(TypeConverter<qb::uuid>::to_text(u), canon);
}

// ----------------------------------------------------------------------------
// from_text
// ----------------------------------------------------------------------------

// from_text<smallint>: valid, out-of-range throw, garbage throw.
TEST(TypeConverterScalarFromText, SmallintParsing) {
    EXPECT_EQ(TypeConverter<smallint>::from_text("100"), static_cast<smallint>(100));
    EXPECT_EQ(TypeConverter<smallint>::from_text("-32768"), static_cast<smallint>(-32768));
    EXPECT_EQ(TypeConverter<smallint>::from_text("32767"), static_cast<smallint>(32767));
    // std::stoi succeeds (fits int) but the value is out of int16 range -> client_error.
    EXPECT_THROW(TypeConverter<smallint>::from_text("40000"), error::client_error);
    EXPECT_THROW(TypeConverter<smallint>::from_text("-40000"), error::client_error);
    EXPECT_THROW(TypeConverter<smallint>::from_text("abc"), error::client_error);
}

// from_text: integer/bigint/float/double valid + garbage throw + float specials.
TEST(TypeConverterScalarFromText, IntegerBigintFloatDoubleParsing) {
    EXPECT_EQ(TypeConverter<integer>::from_text("12345"), 12345);
    EXPECT_EQ(TypeConverter<integer>::from_text("-2147483648"), -2147483648);
    EXPECT_THROW(TypeConverter<integer>::from_text("xyz"), error::client_error);

    EXPECT_EQ(TypeConverter<bigint>::from_text("9223372036854775807"), static_cast<bigint>(9223372036854775807LL));
    EXPECT_EQ(TypeConverter<bigint>::from_text("-100"), static_cast<bigint>(-100));
    EXPECT_THROW(TypeConverter<bigint>::from_text("not-a-number"), error::client_error);

    EXPECT_FLOAT_EQ(TypeConverter<float>::from_text("3.5"), 3.5f);
    EXPECT_THROW(TypeConverter<float>::from_text("garbage"), error::client_error);
    EXPECT_TRUE(std::isnan(TypeConverter<float>::from_text("NaN")));
    EXPECT_TRUE(std::isinf(TypeConverter<float>::from_text("Infinity")));
    EXPECT_GT(TypeConverter<float>::from_text("Infinity"), 0.0f);
    EXPECT_TRUE(std::isinf(TypeConverter<float>::from_text("-Infinity")));
    EXPECT_LT(TypeConverter<float>::from_text("-Infinity"), 0.0f);

    EXPECT_DOUBLE_EQ(TypeConverter<double>::from_text("2.71828"), 2.71828);
    EXPECT_THROW(TypeConverter<double>::from_text("garbage"), error::client_error);
    EXPECT_TRUE(std::isnan(TypeConverter<double>::from_text("NaN")));
    EXPECT_TRUE(std::isinf(TypeConverter<double>::from_text("Infinity")));
    EXPECT_GT(TypeConverter<double>::from_text("Infinity"), 0.0);
    EXPECT_TRUE(std::isinf(TypeConverter<double>::from_text("-Infinity")));
    EXPECT_LT(TypeConverter<double>::from_text("-Infinity"), 0.0);
}

// from_text<bool>: the exact spellings of both answers; anything else is no boolean.
TEST(TypeConverterScalarFromText, BoolTruthySet) {
    for (const char *t : {"t", "true", "1", "yes", "y", "on"})
        EXPECT_TRUE(TypeConverter<bool>::from_text(t)) << "expected true for '" << t << "'";
    for (const char *f : {"f", "false", "0", "no", "n", "off"})
        EXPECT_FALSE(TypeConverter<bool>::from_text(f)) << "expected false for '" << f << "'";
    // The server writes "t" and "f": another text, a true one in capitals for one, was read as false.
    for (const char *other : {"", "TRUE", "True", "Y", "ON", "2", "maybe"})
        EXPECT_THROW((void) TypeConverter<bool>::from_text(other), error::client_error) << "'" << other << "'";
}

// from_text<bytea>: "\\x..." hex decode and raw verbatim copy.
TEST(TypeConverterScalarFromText, ByteaHexAndRaw) {
    auto hex = TypeConverter<std::vector<byte>>::from_text("\\xDEADBEEF");
    ASSERT_EQ(hex.size(), 4u);
    EXPECT_EQ(static_cast<unsigned char>(hex[0]), 0xDE);
    EXPECT_EQ(static_cast<unsigned char>(hex[1]), 0xAD);
    EXPECT_EQ(static_cast<unsigned char>(hex[2]), 0xBE);
    EXPECT_EQ(static_cast<unsigned char>(hex[3]), 0xEF);

    // No "\x" marker -> copied byte-for-byte.
    auto raw = TypeConverter<std::vector<byte>>::from_text("hello");
    ASSERT_EQ(raw.size(), 5u);
    EXPECT_EQ(std::string(raw.begin(), raw.end()), "hello");
}

// UUID from_text: valid parses, invalid throws.
//
// The generic primary template's value_or(qb::uuid{}) fallback is dead code for
// qb::uuid because TypeConverter<qb::uuid> is a full specialization whose from_text()
// THROWS std::runtime_error on an invalid UUID. We test the reachable behavior.
TEST(TypeConverterScalarFromText, UuidInvalidThrows) {
    const std::string canon = "550e8400-e29b-41d4-a716-446655440000";
    EXPECT_EQ(TypeConverter<qb::uuid>::from_text(canon), qb::uuid::from_string(canon).value());
    EXPECT_THROW(TypeConverter<qb::uuid>::from_text("not-a-uuid"), error::client_error);
    EXPECT_THROW(TypeConverter<qb::uuid>::from_text(""), error::client_error);
}

// ----------------------------------------------------------------------------
// from_binary against PostgreSQL *_send() ground truth (no self-roundtrip)
// ----------------------------------------------------------------------------

// smallint/integer/bigint: known big-endian wire bytes decode to the known value.
// Replaces the legacy self-roundtrip read tests (createBinaryBuffer -> read_T -> ==v).
TEST(TypeConverterScalarFromBinary, IntegerFamilyGroundTruth) {
    // int2 12345 = 0x3039.
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("3039")), static_cast<smallint>(12345));
    // int2 0xFFFF = -1 (two's complement).
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("ffff")), static_cast<smallint>(-1));
    // int2 0x8000 = -32768.
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("8000")), std::numeric_limits<smallint>::min());

    // int4 987654321 = 0x3ADE68B1.
    EXPECT_EQ(TypeConverter<integer>::from_binary(hex_to_bytes("3ade68b1")), 987654321);
    // int4 0x80000000 = INT32_MIN.
    EXPECT_EQ(TypeConverter<integer>::from_binary(hex_to_bytes("80000000")), std::numeric_limits<integer>::min());

    // int8 INT64_MAX = 0x7FFFFFFFFFFFFFFF.
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("7fffffffffffffff")), std::numeric_limits<bigint>::max());
    // int8 0x8000000000000000 = INT64_MIN.
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("8000000000000000")), std::numeric_limits<bigint>::min());
}

// float4 / float8 known IEEE-754 big-endian bit patterns + NaN/±Inf.
TEST(TypeConverterScalarFromBinary, FloatDoubleGroundTruthAndSpecials) {
    // float4 1.5 = 0x3FC00000.
    EXPECT_FLOAT_EQ(TypeConverter<float>::from_binary(hex_to_bytes("3fc00000")), 1.5f);
    // float4 -2.5 = 0xC0200000.
    EXPECT_FLOAT_EQ(TypeConverter<float>::from_binary(hex_to_bytes("c0200000")), -2.5f);
    // float8 1.5 = 0x3FF8000000000000.
    EXPECT_DOUBLE_EQ(TypeConverter<double>::from_binary(hex_to_bytes("3ff8000000000000")), 1.5);
    // float8 -2.5 = 0xC004000000000000.
    EXPECT_DOUBLE_EQ(TypeConverter<double>::from_binary(hex_to_bytes("c004000000000000")), -2.5);

    // Specials. float4 NaN=0x7FC00000, +Inf=0x7F800000, -Inf=0xFF800000.
    EXPECT_TRUE(std::isnan(TypeConverter<float>::from_binary(hex_to_bytes("7fc00000"))));
    EXPECT_TRUE(std::isinf(TypeConverter<float>::from_binary(hex_to_bytes("7f800000"))));
    EXPECT_GT(TypeConverter<float>::from_binary(hex_to_bytes("7f800000")), 0.0f);
    EXPECT_TRUE(std::isinf(TypeConverter<float>::from_binary(hex_to_bytes("ff800000"))));
    EXPECT_LT(TypeConverter<float>::from_binary(hex_to_bytes("ff800000")), 0.0f);
    // float8 +Inf=0x7FF0000000000000, -Inf=0xFFF0000000000000.
    EXPECT_TRUE(std::isinf(TypeConverter<double>::from_binary(hex_to_bytes("7ff0000000000000"))));
    EXPECT_GT(TypeConverter<double>::from_binary(hex_to_bytes("7ff0000000000000")), 0.0);
    EXPECT_TRUE(std::isinf(TypeConverter<double>::from_binary(hex_to_bytes("fff0000000000000"))));
    EXPECT_LT(TypeConverter<double>::from_binary(hex_to_bytes("fff0000000000000")), 0.0);
}

// Malformed/undersized buffers must throw, never read out of bounds.
TEST(TypeConverterScalarFromBinary, MalformedShortBufferThrows) {
    const std::vector<byte> one(1, byte{0});
    EXPECT_THROW(TypeConverter<smallint>::from_binary(one), std::runtime_error);
    EXPECT_THROW(TypeConverter<bigint>::from_binary(one), std::runtime_error);
    EXPECT_THROW(TypeConverter<float>::from_binary(one), std::runtime_error);
    EXPECT_THROW(TypeConverter<double>::from_binary(one), std::runtime_error);
    EXPECT_THROW(TypeConverter<bool>::from_binary(std::span<const byte>{}), std::runtime_error);
}

// Generic from_binary<integer>: size-dispatch (2/4/8 bytes) + overflow throw.
TEST(TypeConverterScalarFromBinary, IntegerSizeDispatch) {
    // 2-byte BE (int2 read, widened): 0x0064 == 100.
    EXPECT_EQ(TypeConverter<integer>::from_binary(hex_to_bytes("0064")), 100);
    // 4-byte BE: 0x0000002a == 42.
    EXPECT_EQ(TypeConverter<integer>::from_binary(hex_to_bytes("0000002a")), 42);
    // 8-byte BE in int32 range: 42.
    EXPECT_EQ(TypeConverter<integer>::from_binary(hex_to_bytes("000000000000002a")), 42);
    // 8-byte BE > INT32_MAX (2147483648) -> std::runtime_error.
    EXPECT_THROW(TypeConverter<integer>::from_binary(hex_to_bytes("0000000080000000")), std::runtime_error);
    // 8-byte BE < INT32_MIN (-2147483649) -> std::runtime_error.
    EXPECT_THROW(TypeConverter<integer>::from_binary(hex_to_bytes("ffffffff7fffffff")), std::runtime_error);
}

// The two others read the three widths as <integer> does, each value whole and held to the range of the type asked for.
TEST(TypeConverterScalarFromBinary, BigintReadsEveryWidth) {
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("000000000000002a")), bigint{42});
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("7fffffffffffffff")), std::numeric_limits<bigint>::max());
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("8000000000000000")), std::numeric_limits<bigint>::min());
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("0064")), bigint{100});
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("8000")), bigint{-32768});
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("0000002a")), bigint{42});
    EXPECT_EQ(TypeConverter<bigint>::from_binary(hex_to_bytes("80000000")), bigint{std::numeric_limits<integer>::min()});
    EXPECT_THROW(TypeConverter<bigint>::from_binary(hex_to_bytes("01")), std::runtime_error);
}

TEST(TypeConverterScalarFromBinary, SmallintReadsEveryWidthWithinItsRange) {
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("0064")), smallint{100});
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("8000")), std::numeric_limits<smallint>::min());
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("0000002a")), smallint{42});
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("00007fff")), std::numeric_limits<smallint>::max());
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("ffff8000")), std::numeric_limits<smallint>::min());
    EXPECT_EQ(TypeConverter<smallint>::from_binary(hex_to_bytes("ffffffffffffffd6")), smallint{-42});
    for (const char *past : {"00008000", "ffff7fff", "0000000000008000", "ffffffffffff7fff", "0000000100000001"})
        EXPECT_THROW(TypeConverter<smallint>::from_binary(hex_to_bytes(past)), std::runtime_error) << past;
    EXPECT_THROW(TypeConverter<smallint>::from_binary(hex_to_bytes("01")), std::runtime_error);
}

// Generic from_binary<bool> + UUID specialization edge sizes.
TEST(TypeConverterScalarFromBinary, BoolAndUuidEdgeSizes) {
    EXPECT_TRUE(TypeConverter<bool>::from_binary(hex_to_bytes("01")));
    EXPECT_FALSE(TypeConverter<bool>::from_binary(hex_to_bytes("00")));
    EXPECT_TRUE(TypeConverter<bool>::from_binary(hex_to_bytes("ff"))); // any non-zero byte is true

    // UUID 15-byte span: neither 16 nor >= 20 -> "Buffer too small for UUID" throw.
    std::vector<byte> fifteen(15, static_cast<byte>(0x11));
    EXPECT_THROW(TypeConverter<qb::uuid>::from_binary(fifteen), std::runtime_error);

    // UUID 16-byte value decodes to the canonical form.
    auto u = TypeConverter<qb::uuid>::from_binary(hex_to_bytes("550e8400e29b41d4a716446655440000"));
    EXPECT_EQ(u, qb::uuid::from_string("550e8400-e29b-41d4-a716-446655440000").value());

    // UUID 20-byte length-prefixed value: a 4-byte prefix precedes the 16 raw
    // bytes (the >= 20 path that strips the prefix and reads from offset 4).
    auto prefixed = TypeConverter<qb::uuid>::from_binary(hex_to_bytes("00000010550e8400e29b41d4a716446655440000"));
    EXPECT_EQ(prefixed, qb::uuid::from_string("550e8400-e29b-41d4-a716-446655440000").value());
}

// ----------------------------------------------------------------------------
// Generic TypeConverter<T>::to_binary for the scalar types (the encoder half).
//
// The encode suite drives scalar binding through ParamSerializer::add_* (which call
// write_*), and serialize_params only ever forwards int / std::string / bool to the
// generic to_binary. The remaining scalar branches of the primary-template to_binary
// (smallint / bigint / float / double / bytea / UUID / timestamptz) are otherwise
// never exercised. Each case strips the 4-byte big-endian length prefix to_binary
// writes, then compares the VALUE bytes to PostgreSQL *send() ground truth (captured
// via `encode(int2send(...),'hex')` etc. on PG 18.4).
// ----------------------------------------------------------------------------

namespace {
// to_binary frames as [int32 big-endian length][value]. Return (declared_len, value).
template <typename T>
std::pair<integer, std::vector<byte>>
encode_value(const T &v) {
    std::vector<byte> buf;
    TypeConverter<T>::to_binary(v, buf);
    EXPECT_GE(buf.size(), 4u);
    integer len_be;
    std::memcpy(&len_be, buf.data(), sizeof(integer));
    return {static_cast<integer>(ntohl(static_cast<uint32_t>(len_be))), std::vector<byte>(buf.begin() + 4, buf.end())};
}
} // namespace

TEST(TypeConverterScalarToBinary, BoolEncodesLengthOnePlusByte) {
    auto [len, val] = encode_value<bool>(true);
    EXPECT_EQ(len, 1);
    ASSERT_EQ(val.size(), 1u);
    EXPECT_EQ(static_cast<unsigned char>(val[0]), 0x01);

    auto [len0, val0] = encode_value<bool>(false);
    EXPECT_EQ(len0, 1);
    ASSERT_EQ(val0.size(), 1u);
    EXPECT_EQ(static_cast<unsigned char>(val0[0]), 0x00);
}

TEST(TypeConverterScalarToBinary, IntegerFamilyAgainstSendGroundTruth) {
    // int2send(12345)=3039, int2send(-32768)=8000.
    {
        auto [len, val] = encode_value<smallint>(static_cast<smallint>(12345));
        EXPECT_EQ(len, 2);
        EXPECT_EQ(val, hex_to_bytes("3039"));
    }
    {
        auto [len, val] = encode_value<smallint>(std::numeric_limits<smallint>::min());
        EXPECT_EQ(len, 2);
        EXPECT_EQ(val, hex_to_bytes("8000"));
    }
    // int4send(987654321)=3ade68b1.
    {
        auto [len, val] = encode_value<integer>(987654321);
        EXPECT_EQ(len, 4);
        EXPECT_EQ(val, hex_to_bytes("3ade68b1"));
    }
    // int8send(INT64_MAX)=7fffffffffffffff, int8send(-1)=ffffffffffffffff.
    {
        auto [len, val] = encode_value<bigint>(std::numeric_limits<bigint>::max());
        EXPECT_EQ(len, 8);
        EXPECT_EQ(val, hex_to_bytes("7fffffffffffffff"));
    }
    {
        auto [len, val] = encode_value<bigint>(static_cast<bigint>(-1));
        EXPECT_EQ(len, 8);
        EXPECT_EQ(val, hex_to_bytes("ffffffffffffffff"));
    }
}

TEST(TypeConverterScalarToBinary, FloatDoubleAgainstSendGroundTruth) {
    // float4send(1.5)=3fc00000.
    {
        auto [len, val] = encode_value<float>(1.5f);
        EXPECT_EQ(len, 4);
        EXPECT_EQ(val, hex_to_bytes("3fc00000"));
    }
    // float8send(-2.5)=c004000000000000.
    {
        auto [len, val] = encode_value<double>(-2.5);
        EXPECT_EQ(len, 8);
        EXPECT_EQ(val, hex_to_bytes("c004000000000000"));
    }
    // NaN / +Inf bit patterns are preserved big-endian (float4 NaN=7fc00000).
    {
        auto [len, val] = encode_value<float>(std::numeric_limits<float>::quiet_NaN());
        EXPECT_EQ(len, 4);
        EXPECT_EQ(static_cast<unsigned char>(val[0]) & 0x7Fu, 0x7Fu); // exponent all-ones
    }
}

TEST(TypeConverterScalarToBinary, ByteaAndUuidAndTimestamp) {
    // bytea: length == byte count, value == raw bytes (no escaping).
    {
        std::vector<byte> raw = hex_to_bytes("deadbeef");
        auto [len, val]       = encode_value<std::vector<byte>>(raw);
        EXPECT_EQ(len, 4);
        EXPECT_EQ(val, raw);
    }
    // Empty bytea is a valid zero-length value (length 0, no payload) — NOT a NULL.
    {
        auto [len, val] = encode_value<std::vector<byte>>(std::vector<byte>{});
        EXPECT_EQ(len, 0);
        EXPECT_TRUE(val.empty());
    }
    // UUID: 16 raw bytes, length 16. uuid_send(...) ground truth.
    {
        qb::uuid u      = qb::uuid::from_string("550e8400-e29b-41d4-a716-446655440000").value();
        auto [len, val] = encode_value<qb::uuid>(u);
        EXPECT_EQ(len, 16);
        EXPECT_EQ(val, hex_to_bytes("550e8400e29b41d4a716446655440000"));
    }
    // timestamptz: 8 bytes micros-since-2000, big-endian. timestamptz_send ground truth.
    {
        qb::wall_time ts = TypeConverter<qb::wall_time>::from_binary(hex_to_bytes("0002b6b29f385180"));
        auto [len, val]  = encode_value<qb::wall_time>(ts);
        EXPECT_EQ(len, 8);
        EXPECT_EQ(val, hex_to_bytes("0002b6b29f385180"));
    }
}

// std::optional<T>::to_binary: present delegates to the inner encoder; nullopt writes
// the -1 length sentinel (0xFFFFFFFF) and no payload. Also covers optional to_text
// (delegate vs "") and optional from_text (empty -> nullopt vs delegate).
TEST(TypeConverterScalarOptional, ToBinaryToTextFromText) {
    // present integer -> identical to the bare int4 encoding (len 4, value 0000002a).
    {
        std::vector<byte> buf;
        TypeConverter<std::optional<integer>>::to_binary(std::optional<integer>{42}, buf);
        ASSERT_EQ(buf.size(), 8u);
        EXPECT_EQ(std::vector<byte>(buf.begin() + 4, buf.end()), hex_to_bytes("0000002a"));
    }
    // nullopt -> exactly the 4-byte -1 sentinel, no payload.
    {
        std::vector<byte> buf;
        TypeConverter<std::optional<integer>>::to_binary(std::optional<integer>{}, buf);
        ASSERT_EQ(buf.size(), 4u);
        EXPECT_EQ(buf, hex_to_bytes("ffffffff"));
    }
    // to_text: present delegates, nullopt -> "".
    EXPECT_EQ(TypeConverter<std::optional<integer>>::to_text(std::optional<integer>{7}), "7");
    EXPECT_EQ(TypeConverter<std::optional<integer>>::to_text(std::optional<integer>{}), "");
    // from_text: empty -> nullopt, non-empty delegates to the inner from_text.
    EXPECT_FALSE(TypeConverter<std::optional<integer>>::from_text("").has_value());
    auto some = TypeConverter<std::optional<integer>>::from_text("123");
    ASSERT_TRUE(some.has_value());
    EXPECT_EQ(*some, 123);
    // optional<string> empty text -> nullopt (the inner is std::string, still empty=>null).
    EXPECT_FALSE(TypeConverter<std::optional<std::string>>::from_text("").has_value());
}

// ----------------------------------------------------------------------------
// TypeConverter<std::string> (NUMERIC-as-text specialization) and get_oid()
// ----------------------------------------------------------------------------

TEST(TypeConverterStringTest, NumericAsTextSpecialization) {
    EXPECT_EQ(TypeConverter<std::string>::get_oid(), static_cast<integer>(oid::text));

    // to_binary writes the Bind [int32 len][bytes] framing; from_binary receives the
    // field VALUE bytes only (the protocol already stripped the per-field length
    // prefix) and must read them VERBATIM. So a to_binary->from_binary self-round-trip
    // is NOT identity: from_binary sees the 4-byte length header as part of the value.
    std::vector<byte> buf;
    TypeConverter<std::string>::to_binary("12.5", buf);
    ASSERT_EQ(buf.size(), 4u + 4u);
    EXPECT_EQ(TypeConverter<std::string>::from_binary(buf), std::string("\0\0\0\x04"
                                                                        "12.5",
                                                                        8));

    // Value bytes are returned exactly, including leading NULs (a binary string / bytea
    // beginning with NUL must NOT be mistaken for a length prefix and stripped).
    EXPECT_EQ(TypeConverter<std::string>::from_binary(hex_to_bytes("0000")), std::string("\0\0", 2));
    EXPECT_EQ(TypeConverter<std::string>::from_binary(hex_to_bytes("00000000")), std::string("\0\0\0\0", 4));

    // No prefix interpretation: these 9 bytes decode to themselves, not "hello".
    EXPECT_EQ(TypeConverter<std::string>::from_binary(hex_to_bytes("0000000568656c6c6f")), std::string("\0\0\0\x05hello", 9));
    // The value bytes "hello" alone decode to "hello".
    EXPECT_EQ(TypeConverter<std::string>::from_binary(hex_to_bytes("68656c6c6f")), "hello");
    // Empty value -> empty string (not a throw).
    EXPECT_TRUE(TypeConverter<std::string>::from_binary(std::vector<byte>{}).empty());

    // to_text / from_text are identity for the NUMERIC-as-text converter.
    EXPECT_EQ(TypeConverter<std::string>::to_text("123.456"), "123.456");
    EXPECT_EQ(TypeConverter<std::string>::from_text("123.456"), "123.456");
}

// get_oid() for the scalar converters (precise wire OIDs).
TEST(TypeConverterScalarOid, KnownOids) {
    EXPECT_EQ(TypeConverter<bool>::get_oid(), static_cast<integer>(oid::boolean));
    EXPECT_EQ(TypeConverter<smallint>::get_oid(), static_cast<integer>(oid::int2));
    EXPECT_EQ(TypeConverter<integer>::get_oid(), static_cast<integer>(oid::int4));
    EXPECT_EQ(TypeConverter<bigint>::get_oid(), static_cast<integer>(oid::int8));
    EXPECT_EQ(TypeConverter<float>::get_oid(), static_cast<integer>(oid::float4));
    EXPECT_EQ(TypeConverter<double>::get_oid(), static_cast<integer>(oid::float8));
    EXPECT_EQ(TypeConverter<std::vector<byte>>::get_oid(), static_cast<integer>(oid::bytea));
    EXPECT_EQ(TypeConverter<qb::uuid>::get_oid(), static_cast<integer>(oid::uuid));
}

// The two OID sources — type_mapping<T> (via get_type_oid<T>(), used for prepared-statement
// parameter type lists) and TypeConverter<T>::get_oid() — must agree for every supported
// type. They historically diverged: numeric and std::chrono::duration had a correct
// TypeConverter OID but no type_mapping spec, so get_type_oid<> silently fell back to 705
// ('unknown'). The generic type_mapping fallback is now a hard compile error, and these
// specs close the gap.
TEST(TypeConverterScalarOid, TypeMappingAgreesWithConverterGetOid) {
    EXPECT_EQ(get_type_oid<bool>(), TypeConverter<bool>::get_oid());
    EXPECT_EQ(get_type_oid<smallint>(), TypeConverter<smallint>::get_oid());
    EXPECT_EQ(get_type_oid<integer>(), TypeConverter<integer>::get_oid());
    EXPECT_EQ(get_type_oid<bigint>(), TypeConverter<bigint>::get_oid());
    EXPECT_EQ(get_type_oid<float>(), TypeConverter<float>::get_oid());
    EXPECT_EQ(get_type_oid<double>(), TypeConverter<double>::get_oid());
    EXPECT_EQ(get_type_oid<std::string>(), TypeConverter<std::string>::get_oid());
    EXPECT_EQ(get_type_oid<qb::uuid>(), TypeConverter<qb::uuid>::get_oid());
    EXPECT_EQ(get_type_oid<qb::json>(), TypeConverter<qb::json>::get_oid());
    // Previously 705-fallback; now resolved.
    EXPECT_EQ(get_type_oid<numeric>(), static_cast<integer>(oid::numeric));
    EXPECT_EQ(get_type_oid<numeric>(), TypeConverter<numeric>::get_oid());
    EXPECT_EQ(get_type_oid<std::chrono::seconds>(), static_cast<integer>(oid::interval));
    EXPECT_EQ(get_type_oid<std::chrono::microseconds>(), static_cast<integer>(oid::interval));
    // std::optional<T> forwards to the inner type's OID, including the newly-mapped ones.
    EXPECT_EQ(get_type_oid<std::optional<numeric>>(), static_cast<integer>(oid::numeric));
    EXPECT_EQ(get_type_oid<std::optional<integer>>(), static_cast<integer>(oid::int4));
}

// `int64_t` is `long` on Linux and `long long` on macOS and Windows, where a `long` has 8 bytes and 4. Both are the integer of
// their size on every platform, one bound or read by a program that names the other type.
namespace {
/// Bound and read, on its own, in an optional and in an array, as the PostgreSQL integer of its width.
template <typename T>
concept integer_by_width = requires(const resultset::row::reference &field, T value, std::optional<T> maybe, std::vector<T> many) {
    requires type_mapping<T>::type_oid == static_cast<integer>(sizeof(T) == 2 ? oid::int2 : sizeof(T) == 4 ? oid::int4 : oid::int8);
    requires type_mapping<std::optional<T>>::type_oid == type_mapping<T>::type_oid;
    requires qb::pg::io::traits::has_parser<T, protocol_data_format::Text>::value;
    requires qb::pg::io::traits::has_parser<T, protocol_data_format::Binary>::value;
    params(value, maybe, many);
    { field.template as<T>() } -> std::same_as<T>;
    { field.template as<std::optional<T>>() } -> std::same_as<std::optional<T>>;
    { field.template as<std::vector<T>>() } -> std::same_as<std::vector<T>>;
    field.to(value);
};
// A program that writes any of the four compiles on every platform: on the one where a name is not the type `int64_t` is, too.
static_assert(integer_by_width<short> && integer_by_width<int> && integer_by_width<long> && integer_by_width<long long>);

template <typename Long>
void
is_the_integer_of_its_size() {
    using sized = std::conditional_t<sizeof(Long) == sizeof(integer), integer, bigint>;
    static_assert(type_mapping<Long>::type_oid == type_mapping<sized>::type_oid);
    static_assert(type_mapping<std::optional<Long>>::type_oid == type_mapping<sized>::type_oid);
    static_assert(qb::pg::io::traits::has_parser<Long, protocol_data_format::Binary>::value);

    for (const sized value : {std::numeric_limits<sized>::min(), sized{-1}, sized{0}, sized{42}, std::numeric_limits<sized>::max()}) {
        const Long as_long = value;
        params     bound(as_long, std::optional<Long>(as_long), std::vector<Long>{as_long, 1});
        params     expected(value, std::optional<sized>(value), std::vector<sized>{value, 1});
        EXPECT_EQ(bound.param_types(), expected.param_types());
        EXPECT_EQ(bound.get(), expected.get());

        const auto [length, octets] = encode_value<Long>(as_long);
        EXPECT_EQ(length, static_cast<integer>(sizeof(Long)));
        EXPECT_EQ(TypeConverter<Long>::from_binary(octets), as_long);
        const std::string text = TypeConverter<sized>::to_text(value);
        EXPECT_EQ(TypeConverter<Long>::to_text(as_long), text);
        EXPECT_EQ(TypeConverter<Long>::from_text(text), as_long);

        const std::vector<Long> both{as_long, 1};
        const std::vector<byte> array      = encode_pg_array<Long>(both);
        const std::string       array_text = TypeConverter<std::vector<Long>>::to_text(both);
        EXPECT_EQ(TypeConverter<std::vector<Long>>::get_oid(), TypeConverter<std::vector<sized>>::get_oid());
        EXPECT_EQ(TypeConverter<std::vector<Long>>::from_binary(array), both);
        EXPECT_EQ(TypeConverter<std::vector<Long>>::from_text(array_text), both);
    }
    EXPECT_THROW((void) TypeConverter<Long>::from_text("9223372036854775808"), error::client_error);
}
} // namespace

TEST(TypeConverterScalarOid, LongAndLongLongAreTheIntegerOfTheirSize) {
    is_the_integer_of_its_size<long>();
    is_the_integer_of_its_size<long long>();
}
