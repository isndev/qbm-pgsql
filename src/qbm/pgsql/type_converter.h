/**
 * @file type_converter.h
 * @brief Type conversion system for the QB PostgreSQL client
 *
 * This file implements a comprehensive type conversion system between C++ and
 * PostgreSQL:
 *
 * - Bidirectional conversion between C++ and PostgreSQL data types
 * - Support for both binary and text PostgreSQL wire formats
 * - Automatic handling of endianness and network byte order
 * - Special value handling (NaN, infinity) for floating-point types
 * - Support for QB-specific types (UUID, Timestamp)
 * - Handling of NULL values via std::optional
 * - Template-based design for compile-time type safety
 *
 * The type converter system is the core component that enables seamless
 * data interchange between the application and PostgreSQL database server.
 *
 * @see qb::pg::detail::TypeConverter
 * @see qb::pg::detail::type_mapping
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>   // errno / ERANGE — distinguish float overflow from subnormal underflow
#include <charconv> // std::to_chars / std::from_chars (locale-independent, round-trip exact)
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <ratio>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <qb/io.h>
#include <qb/io/crypto.h> // qb::crypto::to_hex_string / hex_to_string (bytea hex codec)
#include <qb/system/endian.h>
#include <qb/system/parse.h> // qb::to_number / to_number_prefix (locale-free, non-throwing string->number)
#include <qb/system/time.h>  // qb::safe_gmtime / safe_timegm / civil date helpers
#include <qb/utility/branch_hints.h>

#include "./common.h"
#include "./error.h" // qb::pg::error::client_error (thrown by text/binary converters)
#include "./param_unserializer.h"
#include "./pg_types.h"
#include "./type_mapping.h"

namespace qb::pg::detail {

/**
 * @brief Reentrant, range-checked replacements for std::gmtime / std::localtime.
 *
 * std::gmtime / std::localtime return a pointer into a process-wide static
 * std::tm — a data race when more than one qb VirtualCore formats a timestamp
 * concurrently — and return nullptr for an out-of-range time_t (whereupon the
 * historical callers dereferenced it or passed it to strftime/mktime, i.e. UB
 * / crash). These wrappers use the thread-safe *_r / *_s variants and report
 * failure via the return value.
 */
[[nodiscard]] inline bool
safe_gmtime(std::time_t t, std::tm &out) noexcept {
    // Portable, thread-safe UTC breakdown using pure integer arithmetic
    // (Howard Hinnant's civil-from-days algorithm). We deliberately do NOT
    // delegate to the platform gmtime_s / gmtime_r: the Windows CRT gmtime_s
    // rejects any negative time_t, so every instant before 1970-01-01 would
    // fail there (while POSIX gmtime_r accepts it) — a cross-platform
    // divergence for PostgreSQL TIMESTAMP/DATE values before the Unix epoch.
    // UTC has no timezone/DST state, so the integer computation is exact.
    return qb::safe_gmtime(t, out); // canonical impl in <qb/system/time.h>
}

[[nodiscard]] inline bool
safe_localtime(std::time_t t, std::tm &out) noexcept {
    return qb::safe_localtime(t, out); // canonical impl in <qb/system/time.h>
}

/**
 * @brief Portable UTC `std::tm` -> `time_t` (inverse of @ref safe_gmtime).
 *
 * Pure integer arithmetic (Howard Hinnant's days_from_civil). Used instead of
 * `_mkgmtime` / `timegm`: the Windows CRT `_mkgmtime` returns -1 for any instant
 * before 1970-01-01, so PostgreSQL TIMESTAMP values before the Unix epoch would
 * fail to parse on Windows while working on POSIX. UTC has no DST/timezone
 * state, so the computation is exact and cannot fail for in-range input.
 */
[[nodiscard]] inline std::time_t
safe_timegm(const std::tm &in) noexcept {
    return qb::safe_timegm(in); // canonical impl in <qb/system/time.h>
}

/// PostgreSQL counts a timestamp in microseconds from 2000-01-01 00:00:00 UTC, this many after the Unix epoch.
inline constexpr std::int64_t pg_epoch_usecs = 946684800LL * 1000000LL;

/// The two ends of its int64 are no instants: they spell `infinity` and `-infinity`.
inline constexpr std::int64_t pg_timestamp_infinity       = std::numeric_limits<std::int64_t>::max();
inline constexpr std::int64_t pg_timestamp_minus_infinity = std::numeric_limits<std::int64_t>::min();

/// The microseconds from the Unix epoch of the first and the last timestamp `qb::wall_time` holds. Its range is the C++
/// library's: 1677 to 2262 with libstdc++, where '9999-12-31' is past it. One that counts microseconds holds instants before the
/// first int64 of them counted from 2000; that first one is `-infinity`.
inline constexpr std::int64_t first_wall_usecs = [] {
    constexpr std::int64_t clock = std::chrono::duration_cast<std::chrono::microseconds>(qb::wall_time::min().time_since_epoch()).count();
    constexpr std::int64_t wire  = pg_timestamp_minus_infinity + pg_epoch_usecs + 1;
    return clock > wire ? clock : wire;
}();
inline constexpr std::int64_t last_wall_usecs =
    std::chrono::duration_cast<std::chrono::microseconds>(qb::wall_time::max().time_since_epoch()).count();

/// Throw an `error::client_error`, which names the value and how to read it, when no `qb::wall_time` holds the timestamp
/// @p pg_usecs microseconds after PostgreSQL's epoch: `infinity`, `-infinity`, or a date past the clock.
void check_wall_time(std::int64_t pg_usecs);

/// The instant @p pg_usecs microseconds after PostgreSQL's epoch; throws when `qb::wall_time` does not hold it.
[[nodiscard]] inline qb::wall_time
wall_time_from_pg(std::int64_t pg_usecs) {
    // 2^52 microseconds are 142 years: an instant from 1857 to 2142 is on every clock, and one comparison says so. Another is compared
    // with the clock's own ends, out of line.
    constexpr std::int64_t every_clock = std::int64_t{1} << 52;
    static_assert(first_wall_usecs <= pg_epoch_usecs - every_clock && last_wall_usecs >= pg_epoch_usecs + every_clock);
    if (pg_usecs < -every_clock || pg_usecs >= every_clock)
        check_wall_time(pg_usecs);
    return qb::wall_time{std::chrono::duration_cast<qb::wall_time::duration>(std::chrono::microseconds{pg_usecs + pg_epoch_usecs})};
}

/// Throw the error of a binary timestamp of @p size bytes, which is none.
[[noreturn]] void throw_malformed_timestamp(std::size_t size);

/// The microseconds of a binary TIMESTAMP or TIMESTAMPTZ value, whatever they stand for.
[[nodiscard]] inline std::int64_t
pg_timestamp_from_binary(std::span<const byte> buffer) {
    // The field value is normally EXACTLY 8 bytes — the protocol layer strips
    // any length prefix. A legacy/defensive path also accepts a 4-byte prefix
    // (>= 12 bytes total). A size of 9..11 would make the prefixed read run
    // 1..3 bytes past the buffer on attacker-controlled col_size, so reject it
    // rather than read out of bounds.
    std::int64_t pg_usecs = 0;
    if (buffer.size() == 8)
        std::memcpy(&pg_usecs, buffer.data(), 8);
    else if (buffer.size() >= 12 && std::memcmp(buffer.data(), "\0\0\0\x08", 4) == 0)
        std::memcpy(&pg_usecs, buffer.data() + 4, 8);
    else
        throw_malformed_timestamp(buffer.size());
    return qb::endian::from_big_endian(pg_usecs);
}

/**
 * @brief Append the text `results::json()` gives a binary TIMESTAMP or TIMESTAMPTZ value: PostgreSQL's own, for a session in UTC.
 *
 * "YYYY-MM-DD HH:MM:SS[.ffffff]", then "+00" when @p with_zone (a TIMESTAMPTZ), then " BC" before the year 1; `infinity` and
 * `-infinity` as such. Written from the value itself, not through `qb::wall_time`, so that every row has its text on every platform.
 */
void append_pg_timestamp(std::string &out, std::span<const byte> buffer, bool with_zone);

/// Append the text `results::json()` gives a binary DATE value, PostgreSQL's own: "YYYY-MM-DD[ BC]", or `infinity` and `-infinity`.
void append_pg_date(std::string &out, std::span<const byte> buffer);

/**
 * @brief Decode the shared binary contract for a possibly qualified wall_time.
 *
 * The template remains visible to qualified TypeConverter callers. The canonical
 * non-template entry point delegates to it from type_converter.cpp.
 */
template <typename T>
inline std::decay_t<T>
wall_time_from_binary(std::span<const byte> buffer) {
    static_assert(std::is_same_v<std::decay_t<T>, qb::wall_time>);
    return wall_time_from_pg(pg_timestamp_from_binary(buffer));
}

/**
 * @brief @p span as a @p To, or the `error::client_error` that @p refuse() words when @p To does not hold it.
 *
 * `std::chrono::duration_cast` checks nothing: 300 years of microseconds, read as nanoseconds, came back negative.
 */
template <typename To, typename Rep, typename Period, typename Refuse>
[[nodiscard]] To
checked_duration_cast(const std::chrono::duration<Rep, Period> &span, Refuse &&refuse) {
    using factor = std::ratio_divide<Period, typename To::period>;
    if constexpr (std::is_floating_point_v<typename To::rep>) {
        return std::chrono::duration_cast<To>(span);
    } else if constexpr (std::is_floating_point_v<Rep>) {
        const double     count = std::chrono::duration<double, typename To::period>(span).count();
        constexpr double end   = static_cast<double>(std::numeric_limits<typename To::rep>::max());
        if (!(count > -end && count < end)) // so that what is not a number is refused too
            throw error::client_error(refuse());
        return std::chrono::duration_cast<To>(span);
    } else {
        // The cast multiplies in 64 bits, then divides: both the product and the result must fit.
        if (std::cmp_greater(span.count(), std::numeric_limits<std::int64_t>::max() / factor::num)
            || std::cmp_less(span.count(), std::numeric_limits<std::int64_t>::min() / factor::num)
            || !std::in_range<typename To::rep>(static_cast<std::int64_t>(span.count()) * factor::num / factor::den))
            throw error::client_error(refuse());
        return std::chrono::duration_cast<To>(span);
    }
}

// Is the shortest scientific text of a finite float4 or float8 magnitude >= 2^(p+1)
// a halfway point? p is the binary precision. digits is its positive coefficient (at most
// 9 or 17 digits), exp10 its scale (0..38 or 0..308), so the decimal is digits * 10^exp10.
//
// For m * 2^e the two midpoints are (2m +/- 1) * 2^(e-1). Count the factors of two,
// then compare the odd parts. At a power of two the lower midpoint is closer. Neither
// odd part there (2^(p+1) - 1 below, 2^p + 1 above) is divisible by five for p = 24 or 53.
// So neither can win at a positive scale, and at scale zero the exact integer is closer
// and needs no more digits. This shortcut only answers the shortest-text question.
template <typename Float>
requires(std::is_same_v<Float, float> || std::is_same_v<Float, double>)
bool
pg_float_text_is_halfway(Float magnitude, std::uint64_t digits, int exp10) {
    if (!std::isfinite(magnitude) || magnitude <= 0 || digits == 0 || exp10 < 0 || exp10 > std::numeric_limits<Float>::max_exponent10)
        return false;

    constexpr int mantissa = std::numeric_limits<Float>::digits;
    int           e        = 0;
    const auto    m        = static_cast<std::uint64_t>(std::ldexp(std::frexp(magnitude, &e), mantissa));
    const int     twos     = std::countr_zero(digits);
    if (m == std::uint64_t{1} << (mantissa - 1) || twos + exp10 != e - mantissa - 1)
        return false;
    std::uint64_t odd = digits >> twos;
    for (int i = 0; i < exp10; ++i) {
        if (odd > 2 * m + 1) // it only grows: at most 24 turns, and no overflow
            return false;
        odd *= 5;
    }
    return odd == 2 * m - 1 || odd == 2 * m + 1;
}

// One decimal to_chars takes, PostgreSQL does not: the one exactly halfway between the value and a
// neighbour, which reads back as the value only because a tie goes to the even one. 1e23 is that
// for a float8, and the server writes 9.999999999999999e+22. Such a decimal is shorter than the
// value only as an integer with a trailing zero, so the value is 2^(digits+1) at least and its
// text is scientific with a positive exponent.
template <typename Float>
requires(std::is_same_v<Float, float> || std::is_same_v<Float, double>)
QB_NOINLINE QB_COLD std::string_view
pg_large_float_text(Float value, char (&buf)[64]) {
    const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::scientific);
    if (ec != std::errc{})
        throw error::client_error("failed to format floating-point value as text");

    // Read the shortest scientific text once, skipping the sign and the decimal point.
    const char   *first    = buf + std::signbit(value);
    const char   *p        = first;
    std::uint64_t digits   = 0;
    int           count    = 0;
    int           exponent = 0;
    for (; p != end && *p != 'e'; ++p) {
        if (*p != '.') {
            digits = digits * 10 + static_cast<std::uint64_t>(*p - '0');
            ++count;
        }
    }
    if (end - p < 3 || std::from_chars(p + 2, end, exponent).ec != std::errc{})
        throw error::client_error("failed to read floating-point exponent");

    const char *last = end;
    if (pg_float_text_is_halfway(std::abs(value), digits, exponent - (count - 1))) {
        // The midpoint is on every finer grid. Until the step is smaller than the gap
        // between floats, rounding gives that same midpoint padded with zeros. Then the
        // error is less than half the gap and the last digit cannot be a redundant zero.
        //
        // For n digits the step exceeds |value| * 10^-n. The gap is at most |value| * 2^(1-p)
        // for p binary digits. So at least 7 or 16 digits are needed, at most 9 or 17.
        using limits = std::numeric_limits<Float>;
        for (int n = std::max(count + 1, limits::digits10 + 1); n <= limits::max_digits10; ++n) {
            last = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::scientific, n - 1).ptr;
            if (first[n] != '0') // n digits and a decimal point
                break;
        }
    }
    return {buf, static_cast<std::size_t>(last - buf)};
}

// PostgreSQL chooses the notation by decimal exponent. Compare in the input
// type so that 0.0001f, which rounds below the double threshold, stays plain.
// Both to_chars formats give the shortest round-trip digits without a precision.
template <typename Float>
std::string_view
pg_float_text(Float value, char (&buf)[64]) {
    constexpr Float limit        = static_cast<Float>(std::is_same_v<Float, float> ? 1e6 : 1e15);
    constexpr Float halfway_from = std::is_same_v<Float, float> ? 0x1p25 : 0x1p54;
    static_assert(limit < halfway_from);

    const auto magnitude = std::abs(value);
    if (!(magnitude < halfway_from)) { // includes NaN and both infinities
        if (std::isnan(value))
            return "NaN";
        if (std::isinf(value))
            return value < 0 ? "-Infinity" : "Infinity";
        if constexpr (std::is_same_v<Float, float> || std::is_same_v<Float, double>)
            return pg_large_float_text(value, buf);
    }

    const bool plain     = magnitude == 0 || (magnitude >= static_cast<Float>(1e-4) && magnitude < limit);
    const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value, plain ? std::chars_format::fixed : std::chars_format::scientific);
    if (ec != std::errc{})
        throw error::client_error("failed to format floating-point value as text");
    return {buf, static_cast<std::size_t>(end - buf)};
}

/**
 * @brief Appends the length of a value to @p buffer and makes room behind it for its @p size bytes.
 * @details The encoders of a value of a few bytes write it there, in the buffer the statement sends: one growth a value
 *          (Huly QB-1336). The room is zeroed first, which a long text or bytea would pay for: see append_octets().
 * @return where the value goes, until the buffer changes again
 * @throws std::length_error for more bytes than the length can say (2 GiB)
 */
inline byte *
append_field(std::vector<byte> &buffer, std::size_t size) {
    const integer     length = qb::endian::to_big_endian(checked_param_length(size));
    const std::size_t at     = buffer.size();
    buffer.resize(at + sizeof(length) + size);
    std::memcpy(buffer.data() + at, &length, sizeof(length));
    return buffer.data() + at + sizeof(length);
}

/// Appends the length alone, for a value whose @p size bytes are appended next.
inline void
append_length(std::vector<byte> &buffer, std::size_t size) {
    const integer length = qb::endian::to_big_endian(checked_param_length(size));
    buffer.resize(buffer.size() + sizeof(length));
    std::memcpy(buffer.data() + buffer.size() - sizeof(length), &length, sizeof(length));
}

/// Appends @p size bytes as they are, behind their length. @p data may be null for none.
inline void
append_octets(std::vector<byte> &buffer, const void *data, std::size_t size) {
    append_length(buffer, size);
    if (size)
        buffer.insert(buffer.end(), static_cast<const byte *>(data), static_cast<const byte *>(data) + size);
}

/// The types the wire holds in a fixed number of bytes: a boolean, the integers, the floating-point types.
template <typename T>
inline constexpr bool is_pg_fixed_v = std::is_same_v<T, bool> || std::is_same_v<T, smallint> || std::is_same_v<mapped_integer_t<T>, integer>
                                      || std::is_same_v<mapped_integer_t<T>, bigint> || std::is_same_v<T, float> || std::is_same_v<T, double>;

/// A value of those types as the wire has it: one byte, or an integer in network order.
template <typename T>
constexpr auto
pg_fixed(T value) noexcept {
    static_assert(is_pg_fixed_v<T>);
    if constexpr (std::is_same_v<T, bool>)
        return static_cast<byte>(value);
    else if constexpr (std::is_same_v<T, float>)
        return qb::endian::to_big_endian(std::bit_cast<std::uint32_t>(value)); // IEEE 754
    else if constexpr (std::is_same_v<T, double>)
        return qb::endian::to_big_endian(std::bit_cast<std::uint64_t>(value));
    else
        return qb::endian::to_big_endian(static_cast<mapped_integer_t<T>>(value));
}

/// Appends a value of those types, behind its length.
template <typename T>
void
append_fixed(std::vector<byte> &buffer, T value) {
    const auto wire = pg_fixed(value);
    std::memcpy(append_field(buffer, sizeof(wire)), &wire, sizeof(wire));
}

/**
 * @brief Unified PostgreSQL type conversion system
 *
 * Primary template class providing bidirectional conversion between C++ types
 * and PostgreSQL data formats. This class serves as the foundation for all
 * type conversions in the PostgreSQL client, supporting both binary protocol
 * and text protocol formats.
 *
 * Key features:
 * - OID type identification for each C++ type
 * - C++ to PostgreSQL binary format conversion
 * - C++ to PostgreSQL text format conversion
 * - PostgreSQL binary format to C++ conversion
 * - PostgreSQL text format to C++ conversion
 * - Proper handling of network byte order and endianness
 *
 * @tparam T C++ type to convert to/from PostgreSQL formats
 */
template <typename T>
class TypeConverter {
public:
    using value_type = typename std::decay<T>::type;

    /**
     * @brief Gets the PostgreSQL OID for a C++ type
     *
     * Determines the appropriate PostgreSQL Object Identifier (OID) that
     * corresponds to the C++ type. This is used when sending parameter
     * type information to the server.
     *
     * @return integer PostgreSQL OID corresponding to the C++ type
     */
    static integer
    get_oid() {
        return type_mapping<value_type>::type_oid;
    }

    /**
     * @brief Converts a C++ value to a PostgreSQL binary buffer
     *
     * Serializes a C++ value into the PostgreSQL binary wire format.
     * This method handles proper binary encoding including:
     * - Length prefix for variable-length types
     * - Network byte order (big-endian) conversion
     * - Type-specific binary representations
     * - Special value encoding
     *
     * The binary format is used for efficient data transfer in the
     * PostgreSQL wire protocol, especially for prepared statements.
     *
     * @param value C++ value to convert to PostgreSQL binary format
     * @param buffer Target buffer where the serialized data will be appended
     */
    static void
    to_binary(const value_type &value, std::vector<byte> &buffer) {
        if constexpr (is_pg_fixed_v<value_type>) {
            append_fixed(buffer, value);
        } else if constexpr (std::is_same_v<value_type, std::string> || std::is_same_v<value_type, std::string_view>
                             || std::is_same_v<value_type, bytea> || std::is_same_v<value_type, std::vector<byte>>) {
            // A text goes without a null terminator
            append_octets(buffer, value.data(), value.size());
        } else if constexpr (std::is_same_v<value_type, qb::uuid>) {
            append_octets(buffer, value.as_bytes().data(), value.as_bytes().size());
        } else if constexpr (std::is_same_v<value_type, qb::wall_time>) {
            // A qualified qb::wall_time: the converter of the plain type has the one form.
            TypeConverter<value_type>::to_binary(value, buffer);
        } else if constexpr (detail::ParamUnserializer::is_optional<value_type>::value) {
            // std::optional - delegate to contained type or write NULL
            using inner_type = typename value_type::value_type;

            if (value.has_value()) {
                TypeConverter<inner_type>::to_binary(*value, buffer);
            } else {
                // -1 represents NULL in PostgreSQL binary protocol
                write_integer(buffer, -1);
            }
        } else {
            // Dependent-false: a hard compile error if this primary template is
            // ever instantiated for an unsupported type (instead of the old vacuous
            // sizeof(T)>0 which silently let unsupported types through).
            static_assert(!sizeof(T), "Type not supported for binary conversion");
        }
    }

    /**
     * @brief Converts a C++ value to a PostgreSQL text representation
     *
     * Serializes a C++ value into the PostgreSQL text wire format.
     * This provides human-readable string representations that conform
     * to PostgreSQL's expected text formats for each data type.
     *
     * Features:
     * - Special value handling (NaN, infinity)
     * - Proper formatting for date/time types
     * - Hexadecimal encoding for binary data
     * - Standard formatting for UUID values
     *
     * @param value C++ value to convert to text representation
     * @return std::string Text representation in PostgreSQL format
     */
    static std::string
    to_text(const value_type &value) {
        if constexpr (std::is_same_v<value_type, std::string> || std::is_same_v<value_type, std::string_view>) {
            return std::string(value);
        } else if constexpr (std::is_same_v<value_type, bool>) {
            return value ? "t" : "f";
        } else if constexpr (std::is_integral_v<value_type>) {
            return std::to_string(value);
        } else if constexpr (std::is_floating_point_v<value_type>) {
            char buf[64];
            return std::string(pg_float_text(value, buf));
        } else if constexpr (std::is_same_v<value_type, bytea> || std::is_same_v<value_type, std::vector<byte>>) {
            std::string result = "\\x";
            char        hex[3];

            for (byte b : value) {
                std::snprintf(hex, sizeof(hex), "%02x", static_cast<int>(b) & 0xFF);
                result += hex;
            }

            return result;
        } else if constexpr (std::is_same_v<value_type, qb::uuid>) {
            // UUID to string in standard format: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
            return uuids::to_string(value);
        } else if constexpr (std::is_same_v<value_type, qb::wall_time>) {
            return TypeConverter<value_type>::to_text(value);
        } else if constexpr (detail::ParamUnserializer::is_optional<value_type>::value) {
            if (value.has_value()) {
                return TypeConverter<typename value_type::value_type>::to_text(*value);
            }
            return ""; // NULL is represented by length -1 in the protocol
        } else {
            static_assert(!sizeof(T), "Type not supported for text conversion");
        }
    }

    /**
     * @brief Converts a PostgreSQL binary buffer to a C++ type
     *
     * Deserializes PostgreSQL binary wire format data into an equivalent
     * C++ value. This method handles:
     * - Length prefix parsing for variable-length types
     * - Network byte order (big-endian) to host byte order conversion
     * - Proper handling of NULL values
     * - Type-specific binary parsing
     * - PostgreSQL epoch to Unix time conversion for timestamps
     *
     * @param buffer Buffer containing the PostgreSQL binary format data
     * @return value_type Deserialized C++ value
     * @throws error::client_error If the buffer contains invalid or malformed data (malformed JSON: error::db_error)
     */
    static value_type
    from_binary(std::span<const byte> buffer) {
        static ParamUnserializer unserializer;

        if constexpr (std::is_same_v<value_type, std::string>) {
            // The protocol layer already stripped the per-field length prefix, so the
            // buffer IS the value bytes — read them verbatim. read_string()'s legacy
            // binary-vs-text auto-detection (strip a phantom 4-byte prefix when a NUL
            // is in the first 3 bytes) MISFIRES here and would corrupt a value that
            // begins with a NUL (e.g. a bytea read as a string).
            return unserializer.read_text_string(buffer);
        } else if constexpr (std::is_same_v<value_type, smallint>) {
            // int4 and int8 are read whole, then held to the range of a smallint.
            if (buffer.size() == sizeof(integer) || buffer.size() == sizeof(bigint)) {
                const bigint wide =
                    buffer.size() == sizeof(integer) ? bigint{unserializer.read_integer(buffer)} : unserializer.read_bigint(buffer);
                if (wide > bigint{std::numeric_limits<smallint>::max()} || wide < bigint{std::numeric_limits<smallint>::min()}) {
                    throw error::client_error("Integer value out of range for int16");
                }
                return static_cast<smallint>(wide);
            }
            return unserializer.read_smallint(buffer);
        } else if constexpr (std::is_same_v<mapped_integer_t<value_type>, integer>) {
            // int2: 2-byte BE; int4: 4-byte BE; COUNT(*) and other aggregates: int8 (8-byte).
            if (buffer.size() == sizeof(smallint)) {
                return static_cast<integer>(unserializer.read_smallint(buffer));
            }
            if (buffer.size() == sizeof(bigint)) {
                const bigint wide = unserializer.read_bigint(buffer);
                if (wide > static_cast<bigint>(std::numeric_limits<integer>::max())
                    || wide < static_cast<bigint>(std::numeric_limits<integer>::min())) {
                    throw error::client_error("Integer value out of range for int32");
                }
                return static_cast<integer>(wide);
            }
            return unserializer.read_integer(buffer);
        } else if constexpr (std::is_same_v<mapped_integer_t<value_type>, bigint>) {
            if (buffer.size() == sizeof(integer))
                return unserializer.read_integer(buffer);
            if (buffer.size() == sizeof(smallint))
                return unserializer.read_smallint(buffer);
            return unserializer.read_bigint(buffer);
        } else if constexpr (std::is_same_v<value_type, float>) {
            return unserializer.read_float(buffer);
        } else if constexpr (std::is_same_v<value_type, double>) {
            return unserializer.read_double(buffer);
        } else if constexpr (std::is_same_v<value_type, bool>) {
            // PostgreSQL binary boolean: exactly 1 raw byte (0 = false, non-zero = true).
            // The field value buffer never contains a length prefix — that is stripped
            // by the protocol layer before this function is called.
            if (buffer.empty()) {
                throw error::client_error("Empty buffer for boolean value");
            }
            return buffer[0] != 0;
        } else if constexpr (std::is_same_v<value_type, bytea> || std::is_same_v<value_type, std::vector<byte>>) {
            value_type result;
            result.assign(buffer.begin(), buffer.end());
            return result;
        } else if constexpr (std::is_same_v<value_type, qb::uuid>) {
            // Its sixteen octets, from a uuid or a bytea.
            if (buffer.size() != 16) {
                throw error::client_error("Invalid UUID binary data size");
            }

            // Create UUID from binary data
            std::array<uint8_t, 16> uuid_bytes;
            std::copy_n(buffer.begin(), 16, uuid_bytes.begin());

            return qb::uuid(uuid_bytes);
        } else if constexpr (std::is_same_v<value_type, qb::wall_time>) {
            return wall_time_from_binary<T>(buffer);
        } else if constexpr (detail::ParamUnserializer::is_optional<value_type>::value) {
            // The buffer here is the field's VALUE bytes (the protocol strips the
            // per-field length prefix), and SQL NULL is decided by the caller via
            // field::as -> is_null() BEFORE any converter runs. So a value is always
            // present here — decode the inner type directly. (The previous code sniffed
            // the first 4 bytes for a "-1 NULL prefix" and wrongly turned a genuine
            // all-0xFF value — e.g. int4/int8 == -1 — into std::nullopt.)
            using inner_type = typename value_type::value_type;
            return TypeConverter<inner_type>::from_binary(buffer);
        } else {
            static_assert(!sizeof(T), "Type not supported for conversion from binary");
        }
    }

    /**
     * @brief Converts a PostgreSQL text representation to a C++ type
     *
     * Deserializes a PostgreSQL text format string into an equivalent
     * C++ value. This method provides:
     * - Parsing of PostgreSQL's text format for each data type
     * - Special value recognition (NaN, infinity, null)
     * - Date/time parsing for timestamp formats
     * - Hexadecimal decoding for binary data
     * - UUID string parsing
     * - Proper numeric conversions with bounds checking
     *
     * @param text PostgreSQL text representation to convert
     * @return value_type Deserialized C++ value
     * @throws error::client_error If the text contains invalid or malformed data (malformed JSON: error::db_error)
     * @throws std::out_of_range If numeric values are outside the type's range
     */
    static value_type
    from_text(const std::string &text) {
        if constexpr (std::is_same_v<value_type, std::string>) {
            return text;
        } else if constexpr (std::is_same_v<value_type, smallint>) {
            // PREFIX parse (the std::stoi idiom): skip leading whitespace, take the
            // longest numeric prefix, tolerate trailing characters ("12abc" -> 12).
            // nullopt means no number at all or magnitude past int range -> fail loud.
            const auto v = qb::to_number_prefix<int>(text);
            if (!v)
                throw error::client_error("Cannot parse smallint from text: " + text);
            // int fits 40000, so it would NOT overflow but would silently wrap on the
            // int16 cast (-> -25536). Range-check before narrowing.
            if (*v < std::numeric_limits<smallint>::min() || *v > std::numeric_limits<smallint>::max())
                throw error::client_error("smallint value out of range: " + text);
            return static_cast<smallint>(*v);
        } else if constexpr (std::is_same_v<mapped_integer_t<value_type>, integer>) {
            // PREFIX parse: longest numeric prefix, trailing data ignored ("100 200"
            // -> 100). nullopt on no-number or > int32 magnitude -> client_error
            // (matches std::stoi's out_of_range -> caught -> client_error).
            const auto v = qb::to_number_prefix<int>(text);
            if (!v)
                throw error::client_error("Cannot parse integer from text: " + text);
            return static_cast<integer>(*v);
        } else if constexpr (std::is_same_v<mapped_integer_t<value_type>, bigint>) {
            // PREFIX parse via long long (the std::stoll idiom): "9000000000xyz" ->
            // 9000000000; nullopt on no-number or > int64 magnitude -> client_error.
            const auto v = qb::to_number_prefix<long long>(text);
            if (!v)
                throw error::client_error("Cannot parse bigint from text: " + text);
            return static_cast<bigint>(*v);
        } else if constexpr (std::is_same_v<value_type, float>) {
            // Special values
            if (text == "NaN")
                return std::numeric_limits<float>::quiet_NaN();
            if (text == "Infinity" || text == "inf")
                return std::numeric_limits<float>::infinity();
            if (text == "-Infinity" || text == "-inf")
                return -std::numeric_limits<float>::infinity();
            // PREFIX parse via qb::to_number_prefix<float> (the std::strtof idiom),
            // which folds in the old errno/isinf handling: a SUBNORMAL underflow
            // (e.g. FLT_TRUE_MIN ~1.4e-45) parses EXACTLY to its representable value
            // (std::stof would throw out_of_range on it); a fully-unparseable string
            // ("garbage") yields nullopt -> client_error; a true magnitude overflow
            // ("1e40" > FLT_MAX) yields nullopt -> client_error. Trailing characters
            // are tolerated ("1.5xyz" -> 1.5). from_chars recognises "inf"/"nan"
            // case-insensitively just like strtof.
            if (const auto v = qb::to_number_prefix<float>(text))
                return *v;
            throw error::client_error("Cannot parse float from text: " + text);
        } else if constexpr (std::is_same_v<value_type, double>) {
            // Special values
            if (text == "NaN")
                return std::numeric_limits<double>::quiet_NaN();
            if (text == "Infinity" || text == "inf")
                return std::numeric_limits<double>::infinity();
            if (text == "-Infinity" || text == "-inf")
                return -std::numeric_limits<double>::infinity();
            // PREFIX parse via qb::to_number_prefix<double> (the std::strtod idiom),
            // folding in the old errno/isinf handling: a SUBNORMAL underflow (e.g.
            // DBL_TRUE_MIN ~4.9e-324) parses EXACTLY (std::stod would throw out_of_range
            // on it); a fully-unparseable string ("garbage") -> nullopt -> client_error;
            // a true magnitude overflow ("1e400") -> nullopt -> client_error. Trailing
            // characters are tolerated ("2.5 extra" -> 2.5). from_chars recognises
            // "inf"/"nan" case-insensitively just like strtod.
            if (const auto v = qb::to_number_prefix<double>(text))
                return *v;
            throw error::client_error("Cannot parse double from text: " + text);
        } else if constexpr (std::is_same_v<value_type, bool>) {
            if (text == "t" || text == "true" || text == "1" || text == "yes" || text == "y" || text == "on")
                return true;
            if (text == "f" || text == "false" || text == "0" || text == "no" || text == "n" || text == "off")
                return false;
            // PostgreSQL writes "t" and "f". Anything else is another type's text, not a false.
            throw error::client_error("Cannot parse boolean from text: " + text);
        } else if constexpr (std::is_same_v<value_type, bytea> || std::is_same_v<value_type, std::vector<byte>>) {
            value_type result;

            // Hexadecimal format (\x...)
            if (text.length() >= 2 && text.substr(0, 2) == "\\x") {
                std::string hex = text.substr(2);
                if (hex.length() % 2 != 0)
                    throw error::client_error("invalid bytea hex text: '" + text + "'");
                for (size_t i = 0; i + 1 < hex.length(); i += 2) {
                    // STRICT base-16 parse of exactly one 2-char hex pair. A non-hex
                    // pair ("ZZ") yields nullopt; surface it as error::client_error so
                    // every from_text parser reports malformed input the same way (the
                    // old std::stoi(...,16) threw std::invalid_argument here, caught and
                    // re-wrapped).
                    const auto v = qb::to_number<unsigned int>(std::string_view(hex).substr(i, 2), 16);
                    if (!v)
                        throw error::client_error("invalid bytea hex text: '" + text + "'");
                    result.push_back(static_cast<byte>(*v));
                }
            } else {
                // Raw format
                result.insert(result.end(), text.begin(), text.end());
            }

            return result;
        } else if constexpr (std::is_same_v<value_type, qb::uuid>) {
            // A qualified qb::uuid: the converter of the plain type refuses what is none.
            return TypeConverter<value_type>::from_text(text);
        } else if constexpr (std::is_same_v<value_type, qb::wall_time>) {
            return TypeConverter<value_type>::from_text(text);
        } else if constexpr (detail::ParamUnserializer::is_optional<value_type>::value) {
            using inner_type = typename value_type::value_type;

            if (text.empty()) {
                return std::nullopt;
            }

            return TypeConverter<inner_type>::from_text(text);
        } else {
            static_assert(!sizeof(T), "Type not supported for conversion from text");
        }
    }

    /**
     * @brief Writes an integer to a buffer in network byte order
     *
     * Helper method to append a 32-bit integer to a byte buffer in
     * network byte order (big-endian). This is used to add length
     * prefixes and integer values in the PostgreSQL binary format.
     *
     * @param buffer Target buffer to append the integer to
     * @param value 32-bit integer value to write in network byte order
     */
    static void
    write_integer(std::vector<byte> &buffer, integer value) {
        integer     networkValue = qb::endian::to_big_endian(value);
        const byte *bytes        = reinterpret_cast<const byte *>(&networkValue);
        buffer.insert(buffer.end(), bytes, bytes + sizeof(integer));
    }
};

// Specialization for UUID type
template <>
struct TypeConverter<qb::uuid> {
    using value_type = qb::uuid;

    /**
     * @brief Returns the PostgreSQL OID for UUID type
     *
     * @return integer PostgreSQL type OID for UUID
     */
    static integer
    get_oid() {
        return static_cast<integer>(oid::uuid);
    }

    /**
     * @brief Converts a UUID to PostgreSQL binary format
     *
     * Creates a PostgreSQL binary representation of a UUID, following
     * PostgreSQL format specifications:
     * - 4-byte integer length prefix (16)
     * - 16-byte UUID data
     *
     * @param value The UUID to convert
     * @param buffer The buffer to store the PostgreSQL binary format
     */
    static void to_binary(const qb::uuid &value, std::vector<byte> &buffer);

    /**
     * @brief Converts a UUID to PostgreSQL text format
     *
     * Creates a standard text representation of a UUID in format:
     * xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
     *
     * @param value The UUID to convert
     * @return std::string The PostgreSQL text representation of the UUID
     */
    static std::string
    to_text(const qb::uuid &value) {
        return uuids::to_string(value);
    }

    /**
     * @brief Appends the text form of a UUID to `out`: `to_text` without its string
     *
     * The array literal renderers write each element in place (Huly QB-1087); the 36
     * characters come from the formatter behind `uuids::to_string`.
     *
     * @param out The string the text is appended to
     * @param value The UUID to convert
     */
    static void
    append_text(std::string &out, const qb::uuid &value) {
        char text[36];
        uuids::detail::uuid_text(value, text, false);
        out.append(text, sizeof(text));
    }

    /**
     * @brief Converts PostgreSQL binary format to a UUID
     *
     * Handles binary format conversion from PostgreSQL's UUID type
     * to the qb::uuid C++ type. This specialized implementation handles
     * both formats:
     * - Raw 16-byte UUID without length prefix
     * - Standard PostgreSQL binary format with 4-byte length prefix
     *
     * @param buffer Buffer containing the PostgreSQL binary UUID data
     * @return qb::uuid Converted UUID object
     * @throws error::client_error If the buffer is too small or malformed
     */
    static qb::uuid from_binary(std::span<const byte> buffer);

    /**
     * @brief Converts PostgreSQL text format to a UUID
     *
     * Parses a PostgreSQL text representation of a UUID into a qb::uuid object.
     * Expects the standard UUID format: "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"
     *
     * @param text Text representation of a UUID
     * @return qb::uuid Converted UUID object
     * @throws error::client_error If the text is not a valid UUID format
     */
    static qb::uuid from_text(const std::string &text);

private:
    static void
    write_integer(std::vector<byte> &buffer, integer value) {
        integer     nbo   = qb::endian::to_big_endian(value);
        const byte *bytes = reinterpret_cast<const byte *>(&nbo);
        buffer.insert(buffer.end(), bytes, bytes + sizeof(integer));
    }
};

// Specialization for the canonical UTC instant (qb::wall_time == system_clock).
// Maps to PostgreSQL timestamptz; reads of both timestamp and timestamptz columns
// decode into wall_time (identical micros-since-2000 wire representation).
template <>
struct TypeConverter<qb::wall_time> {
    using value_type = qb::wall_time;

    /**
     * @brief Returns the PostgreSQL OID for the timestamptz type
     *
     * @return integer PostgreSQL type OID for timestamptz
     */
    static integer
    get_oid() {
        return static_cast<integer>(oid::timestamptz);
    }

    /**
     * @brief Converts a Timestamp to PostgreSQL binary format
     *
     * Creates a PostgreSQL binary representation of a timestamp,
     * following PostgreSQL format specifications:
     * - 4-byte integer length prefix (8)
     * - 8-byte timestamp value in microseconds since 2000-01-01
     *
     * @param value The timestamp to convert
     * @param buffer The buffer to store the PostgreSQL binary format
     */
    static void to_binary(const qb::wall_time &value, std::vector<byte> &buffer);

    /**
     * @brief Converts a Timestamp to PostgreSQL text format
     *
     * Creates a standard text representation of a timestamp in ISO 8601 format:
     * YYYY-MM-DD HH:MM:SS.ssssss
     *
     * @param value The timestamp to convert
     * @return std::string The PostgreSQL text representation of the timestamp
     */
    static std::string to_text(const qb::wall_time &value);

    /**
     * @brief Appends the text form of a timestamp to `out`: what `to_text` returns, written in
     *        place (the array literal renderers, Huly QB-1087)
     *
     * Its characters are digits and `-`, ` `, `:`, `.`, `+` only, so an array literal quotes it
     * without escaping anything. On a throw, `out` is unchanged.
     *
     * @param out The string the text is appended to
     * @param value The timestamp to convert
     */
    static void append_text(std::string &out, const qb::wall_time &value);

    /**
     * @brief Converts PostgreSQL binary format to a Timestamp
     *
     * Deserializes a PostgreSQL binary timestamp representation into a qb::wall_time.
     * PostgreSQL timestamps are stored as microseconds since 2000-01-01, while
     * Unix/C++ timestamps are seconds since 1970-01-01.
     *
     * This method handles both:
     * - Raw 8-byte timestamp without length prefix
     * - Standard PostgreSQL binary format with 4-byte length prefix
     *
     * @param buffer Buffer containing the PostgreSQL binary timestamp data
     * @return qb::wall_time Converted timestamp object
     * @throws error::client_error If the buffer is too small or malformed
     */
    static qb::wall_time from_binary(std::span<const byte> buffer);

    /**
     * @brief Converts PostgreSQL text format to a Timestamp
     *
     * Parses a PostgreSQL text representation of a timestamp into a qb::wall_time
     * object. Handles the standard PostgreSQL timestamp format: "YYYY-MM-DD
     * HH:MM:SS.ssssss"
     *
     * @param text Text representation of a timestamp
     * @return qb::wall_time Converted timestamp object
     * @throws error::client_error If the text is not a valid timestamp format
     */
    static qb::wall_time from_text(const std::string &text);

private:
    static void
    write_integer(std::vector<byte> &buffer, integer value) {
        integer     nbo   = qb::endian::to_big_endian(value);
        const byte *bytes = reinterpret_cast<const byte *>(&nbo);
        buffer.insert(buffer.end(), bytes, bytes + sizeof(integer));
    }
};

// Specialization for qb::json (nlohmann::json)
template <>
struct TypeConverter<qb::json> {
    using value_type = qb::json;

    /**
     * @brief Returns the PostgreSQL OID for JSON type
     *
     * @return integer PostgreSQL type OID for JSON
     */
    static integer
    get_oid() {
        return static_cast<integer>(oid::json);
    }

    /**
     * @brief Converts a JSON object to PostgreSQL binary format
     *
     * Creates a PostgreSQL binary representation of a JSON object.
     * For JSON (as opposed to JSONB), PostgreSQL simply expects the text
     * representation of the JSON with a length prefix.
     *
     * @param value The JSON object to convert
     * @param buffer The buffer to store the PostgreSQL binary format
     */
    static void to_binary(const qb::json &value, std::vector<byte> &buffer);

    /**
     * @brief Converts a JSON object to PostgreSQL text format
     *
     * Creates a standard text representation of a JSON object.
     *
     * @param value The JSON object to convert
     * @return std::string The PostgreSQL text representation of the JSON
     */
    static std::string
    to_text(const qb::json &value) {
        return value.dump();
    }

    /**
     * @brief Converts a PostgreSQL binary buffer to a JSON object
     *
     * Deserializes PostgreSQL binary JSON format into a qb::json object.
     * For JSON (unlike JSONB), the format is simply:
     * - 4-byte integer length prefix
     * - JSON content as text
     *
     * @param buffer Buffer containing the PostgreSQL binary format data
     * @return value_type Deserialized JSON object
     * @throws error::db_error If the buffer contains invalid or malformed data
     */
    static value_type from_binary(std::span<const byte> buffer);

    /**
     * @brief Converts a PostgreSQL text representation to a JSON object
     *
     * Parses a JSON string into a qb::json object.
     *
     * @param text PostgreSQL text representation to convert
     * @return value_type Deserialized JSON object
     * @throws error::db_error If the text contains invalid or malformed JSON
     */
    static value_type from_text(const std::string &text);

private:
    static void
    write_integer(std::vector<byte> &buffer, integer value) {
        buffer.resize(buffer.size() + sizeof(integer));
        byte   *dest = &buffer[buffer.size() - sizeof(integer)];
        integer nbo  = qb::endian::to_big_endian(value);
        memcpy(dest, &nbo, sizeof(integer));
    }
};

// Specialization for qb::jsonb
template <>
struct TypeConverter<qb::jsonb> {
    using value_type = qb::jsonb;

    /**
     * @brief Returns the PostgreSQL OID for JSONB type
     *
     * @return integer PostgreSQL type OID for JSONB
     */
    static integer
    get_oid() {
        return static_cast<integer>(oid::jsonb);
    }

    /**
     * @brief Converts a JSONB object to PostgreSQL binary format
     *
     * Creates a PostgreSQL binary representation of a JSONB object.
     * The format consists of:
     * - 4-byte integer length prefix
     * - JSONB version number (1 byte, currently 1)
     * - JSON content in PostgreSQL's binary JSONB format
     *
     * Since the internal JSONB binary format is complex, we first convert to
     * text representation and let PostgreSQL handle the conversion.
     *
     * @param value The JSONB object to convert
     * @param buffer The buffer to store the PostgreSQL binary format
     */
    static void to_binary(const qb::jsonb &value, std::vector<byte> &buffer);

    /**
     * @brief Converts a JSONB object to PostgreSQL text format
     *
     * Creates a standard text representation of a JSONB object.
     *
     * @param value The JSONB object to convert
     * @return std::string The PostgreSQL text representation of the JSONB
     */
    static std::string
    to_text(const qb::jsonb &value) {
        return value.dump();
    }

    /**
     * @brief Converts a PostgreSQL binary buffer to a JSONB object
     *
     * Deserializes PostgreSQL binary JSONB format into a qb::jsonb object.
     * Accepts jsonb_send payload: version byte 1 then UTF-8 JSON, or a 4-byte
     * varlena-style header before that version byte (see jsonb.c).
     *
     * @param buffer Buffer containing the PostgreSQL binary format data
     * @return value_type Deserialized JSONB object
     * @throws error::db_error For malformed data; error::client_error for numeric value loss
     */
    static value_type from_binary(std::span<const byte> buffer);

    /**
     * @brief Converts a PostgreSQL text representation to a JSONB object
     *
     * Parses a JSON string into a qb::jsonb object.
     *
     * @param text PostgreSQL text representation to convert
     * @return value_type Deserialized JSONB object
     * @throws error::db_error For malformed JSON; error::client_error for numeric value loss
     */
    static value_type from_text(const std::string &text);

private:
    static void
    write_integer(std::vector<byte> &buffer, integer value) {
        buffer.resize(buffer.size() + sizeof(integer));
        byte   *dest = &buffer[buffer.size() - sizeof(integer)];
        integer nbo  = qb::endian::to_big_endian(value);
        memcpy(dest, &nbo, sizeof(integer));
    }
};

// ============================================================================
// P2-2: Additional PostgreSQL type specializations
// ============================================================================

/// Appends an INTERVAL behind its length: the microseconds, the days, the months.
void append_pg_interval_field(std::vector<byte> &buffer, std::int64_t micros, std::int32_t days, std::int32_t months);

/// The parameter spelling also works for spans of seconds outside the range of the wire's microseconds.
inline std::optional<std::int64_t>
interval_seconds(std::string_view text) noexcept {
    if (text.ends_with(" seconds"))
        text.remove_suffix(8);
    text = qb::detail::ltrim_ascii_ws(text);
    if (text.starts_with('+')) {
        text.remove_prefix(1);
        if (text.starts_with('-'))
            return std::nullopt;
    }
    return qb::to_number<std::int64_t>(text);
}

qb::calendar_interval parse_pg_interval(const std::string &text);

/**
 * @brief Type converter for std::chrono::duration as PostgreSQL INTERVAL
 *
 * PostgreSQL stores intervals as 16 bytes:
 * - 8 bytes: time in microseconds (int64)
 * - 4 bytes: days (int32)
 * - 4 bytes: months (int32)
 */
template <typename Rep, typename Period>
struct TypeConverter<std::chrono::duration<Rep, Period>> {
    using value_type = std::chrono::duration<Rep, Period>;

    static integer
    get_oid() {
        return static_cast<integer>(oid::interval);
    }

    static void
    to_binary(const value_type &value, std::vector<byte> &buffer) {
        // Convert to microseconds
        const auto micros = checked_duration_cast<std::chrono::microseconds>(value, [] {
            return std::string("a span of more microseconds than an int64 counts, about 292 277 years, is no PostgreSQL interval");
        });
        append_pg_interval_field(buffer, micros.count(), 0, 0);
    }

    static std::string
    to_text(const value_type &value) {
        // Convert to seconds and format
        const auto secs = checked_duration_cast<std::chrono::seconds>(
            value, [] { return std::string("a span of more seconds than an int64 counts is no PostgreSQL interval"); });
        return std::to_string(secs.count()) + " seconds";
    }

    static value_type
    from_binary(std::span<const byte> buffer) {
        // PostgreSQL INTERVAL value is 16 bytes: int64 micros (time), int32 days,
        // int32 months. The protocol layer strips the per-field length prefix, so
        // the result buffer is exactly 16 bytes read from offset 0; the to_binary
        // round-trip path includes the 4-byte length prefix (>= 20 bytes). The
        // previous decoder read only the micros field and silently dropped days
        // and months (e.g. INTERVAL '1 day' decoded to 0).
        std::size_t base;
        if (buffer.size() == 16) {
            base = 0;
        } else if (buffer.size() >= sizeof(integer) + 16) {
            base = sizeof(integer);
        } else {
            throw error::client_error("Invalid INTERVAL binary format");
        }

        auto rd64 = [](const byte *p) {
            int64_t v;
            std::memcpy(&v, p, sizeof(v));
            return qb::endian::from_big_endian(v);
        };
        auto rd32 = [](const byte *p) {
            int32_t v;
            std::memcpy(&v, p, sizeof(v));
            return qb::endian::from_big_endian(v);
        };
        const byte   *p      = buffer.data() + base;
        const int64_t micros = rd64(p + 0);
        const int32_t days   = rd32(p + 8);
        const int32_t months = rd32(p + 12);

        return from_interval({months, days, std::chrono::microseconds{micros}});
    }

    static value_type
    from_text(const std::string &text) {
        if (const auto seconds = interval_seconds(text))
            return checked_duration_cast<value_type>(std::chrono::seconds(*seconds), [&text] {
                return "PostgreSQL interval '" + text + "' is longer than the std::chrono::duration it is read as holds";
            });
        return from_interval(parse_pg_interval(text));
    }

private:
    // Both formats use PostgreSQL's EXTRACT(EPOCH) convention. Each whole year counts as
    // 365.25 days, a residual month as 30 days and a day as 24 hours. The limits of the
    // fold also represent infinite intervals, which have no length.
    static value_type
    from_interval(const qb::calendar_interval &interval) {
        const auto refuse = [&interval] {
            return "PostgreSQL interval '" + interval.to_string()
                   + "' is longer than the std::chrono::duration it is read as holds: read a qb::calendar_interval, which holds every interval";
        };
        const auto     total = interval.to_micros();
        constexpr auto last = std::chrono::microseconds::max(), first = std::chrono::microseconds::min();
        if (total == last || total == first) {
            // The two ends are spans as well, "2562047788:00:54.775807" the longest: only a fold that stopped there is none.
            const auto calendar = qb::calendar_interval{interval.months, interval.days, std::chrono::microseconds{0}}.to_micros();
            const auto clock    = interval.micros;
            if (calendar == last || calendar == first || (clock.count() > 0 ? calendar > last - clock : calendar < first - clock))
                throw error::client_error(refuse());
        }
        return checked_duration_cast<value_type>(total, refuse);
    }
};

// ============================================================================
// std::string <-> PostgreSQL text/varchar
// ============================================================================

/**
 * @brief Type converter for std::string, bound as a PostgreSQL text value.
 *
 * Maps to the `text` OID (25). PostgreSQL implicitly coerces a text Bind value to the
 * target column's actual type (varchar, bpchar, and — because NUMERIC accepts its
 * canonical decimal spelling — numeric, etc.), so a plain std::string parameter works
 * against most textual/decimal columns without an explicit cast. For an EXACT decimal
 * with a guaranteed numeric OID and binary NUMERIC framing, use qb::pg::numeric
 * (TypeConverter<numeric>) instead of a raw std::string.
 *
 * from_binary reads the field value bytes verbatim (see type_converter.cpp); to_binary
 * writes the Bind [int32 len][bytes] framing.
 */
template <>
struct TypeConverter<std::string> {
    using value_type = std::string;

    static integer
    get_oid() {
        // Always the text OID. PostgreSQL coerces text -> the column's real type on Bind;
        // for a value that must carry the numeric OID/format, bind qb::pg::numeric.
        return static_cast<integer>(oid::text);
    }

    static void to_binary(const value_type &value, std::vector<byte> &buffer);

    static std::string
    to_text(const value_type &value) {
        return value;
    }

    static value_type from_binary(std::span<const byte> buffer);

    static value_type
    from_text(const std::string &text) {
        return text;
    }
};

/**
 * @brief Specialized NUMERIC converter for financial precision
 *
 * This is a marker type to distinguish NUMERIC from regular TEXT.
 * Usage: TypeConverter<qb::pg::numeric>::from_text("123.456")
 */
struct numeric {
    std::string value;

    numeric() = default;
    explicit numeric(const std::string &v)
        : value(v) {}
    explicit numeric(const char *v)
        : value(v) {}

    // NOTE: numeric is an EXACT decimal carried as its canonical text form
    // (string in, string out). It is intentionally NOT an arithmetic type — a
    // faithful arbitrary-precision decimal belongs in a dedicated type, not here.
    // A previous operator+ did "(" + a + "+" + b + ")" string concatenation
    // masquerading as addition, which silently corrupted the value; it was removed.

    bool
    operator==(const numeric &other) const {
        return value == other.value;
    }

    const std::string &
    str() const {
        return value;
    }
};

// numeric's type_mapping lives here (not in type_mapping.h) because the numeric type is
// only declared above. Keeps the two OID sources (type_mapping<T> and
// TypeConverter<T>::get_oid) in agreement for the exact-decimal type.
template <>
struct type_mapping<numeric> {
    static constexpr integer type_oid = 1700;
}; // numeric

/**
 * @brief Decode PostgreSQL binary NUMERIC (value bytes, no length prefix) into a
 *        canonical decimal string. Mirrors PostgreSQL's numeric_out.
 *
 * Wire layout, all big-endian: int16 ndigits, int16 weight (signed; base-10000
 * limb position of the first digit), uint16 sign (0x0000 = positive, 0x4000 =
 * negative, 0xC000 = NaN, 0xD000 = +Infinity, 0xF000 = -Infinity), uint16 dscale
 * (display scale), then ndigits × int16 base-10000 "digits" (each 0..9999).
 */
std::string decode_pg_numeric(const byte *data, std::size_t size);

/**
 * @brief Append the canonical decimal text of a binary NUMERIC (value bytes, no length prefix)
 *        to `out`: what decode_pg_numeric returns, written in place (Huly QB-1087).
 */
void append_pg_numeric_text(std::string &out, const byte *data, std::size_t size);

/**
 * @brief Encode a decimal string into PostgreSQL binary NUMERIC value bytes (no
 *        length prefix). Inverse of decode_pg_numeric; mirrors set_var_from_str.
 *
 * @param in Canonical decimal text (optionally signed, optional fraction); the
 *           special tokens "NaN", "Infinity"/"+Infinity" and "-Infinity" map to
 *           the corresponding NUMERIC sign words.
 * @return std::vector<byte> Big-endian NUMERIC value bytes (header + limbs), no
 *         length prefix.
 */
std::vector<byte> encode_pg_numeric(const std::string &in);

template <>
struct TypeConverter<numeric> {
    using value_type = numeric;

    static integer
    get_oid() {
        return static_cast<integer>(oid::numeric); // 1700
    }

    static void to_binary(const value_type &num, std::vector<byte> &buffer);

    static std::string
    to_text(const value_type &num) {
        return num.str();
    }

    static value_type from_binary(std::span<const byte> buffer);

    /// Append the text `from_binary(buffer).str()` holds to `out`, without the `numeric` (Huly QB-1087).
    static void append_text_from_binary(std::string &out, std::span<const byte> buffer);

    static value_type
    from_text(const std::string &text) {
        return numeric(text);
    }
};

// ============================================================================
// DATE / TIME / TIMETZ / INTERVAL → qb core civil vocabulary (canonical)
//
// These map the PostgreSQL wire formats onto qb::date / qb::time_of_day /
// qb::time_of_day_tz / qb::calendar_interval (qb/system/time.h) — the canonical
// (and only) way to read/bind temporal columns.
//
// Contract: to_binary appends [int32 length][value]; from_binary gets the value
// bytes only (the protocol strips the per-field length prefix), with a defensive
// path that also accepts the prefixed form so to_binary→from_binary round-trips.
// ============================================================================

/// PostgreSQL DATE: int32 days since 2000-01-01; qb::date counts days since the
/// Unix epoch, hence the 10957-day epoch offset.
template <>
struct TypeConverter<qb::date> {
    using value_type                                = qb::date;
    static constexpr std::int32_t DAYS_1970_TO_2000 = 10957;
    /// The two ends of PostgreSQL's int32 are no days: they spell `infinity` and `-infinity`.
    static constexpr std::int32_t PG_INFINITY       = std::numeric_limits<std::int32_t>::max();
    static constexpr std::int32_t PG_MINUS_INFINITY = std::numeric_limits<std::int32_t>::min();

    static integer
    get_oid() {
        return static_cast<integer>(oid::date);
    }
    /// @throws error::client_error for a day before PostgreSQL's int32, or the one its `-infinity` is written with
    static void to_binary(const value_type &d, std::vector<byte> &buffer);
    /// "YYYY-MM-DD", as PostgreSQL writes and reads it: a year before the year 1 counted back from it, " BC" after the date.
    static std::string to_text(const value_type &d);
    /// @throws error::client_error for `infinity` and `-infinity`, which are no days, and for a value of another type
    static value_type from_binary(std::span<const byte> buffer);
    /// The same values and the same refusals from "YYYY-MM-DD[ BC]"; @throws error::client_error as well for what is no date.
    static value_type from_text(const std::string &text);
};

/// PostgreSQL TIME: int64 microseconds since midnight; maps 1:1 to qb::time_of_day.
template <>
struct TypeConverter<qb::time_of_day> {
    using value_type = qb::time_of_day;

    static integer
    get_oid() {
        return static_cast<integer>(oid::time);
    }
    static void to_binary(const value_type &t, std::vector<byte> &buffer);
    static std::string
    to_text(const value_type &t) {
        return t.to_string();
    }
    static value_type from_binary(std::span<const byte> buffer);
    /// @throws error::client_error for what does not read as "HH:MM:SS[.ffffff]"
    static value_type from_text(const std::string &text);
};

/// PostgreSQL TIMETZ: int64 micros + int32 zone (seconds WEST of UTC). qb::time_of_day_tz
/// stores an east-positive offset, so the zone is negated in both directions.
template <>
struct TypeConverter<qb::time_of_day_tz> {
    using value_type = qb::time_of_day_tz;

    static integer
    get_oid() {
        return static_cast<integer>(oid::timetz);
    }
    static void to_binary(const value_type &z, std::vector<byte> &buffer);
    static std::string
    to_text(const value_type &z) {
        return z.to_string();
    }
    static value_type from_binary(std::span<const byte> buffer);
    static value_type from_text(const std::string &text);
};

/// PostgreSQL INTERVAL: int64 micros + int32 days + int32 months. qb::calendar_interval
/// keeps the three fields separate (lossless); the std::chrono::duration converter
/// above remains as a lossy "total span" convenience.
template <>
struct TypeConverter<qb::calendar_interval> {
    using value_type = qb::calendar_interval;

    static integer
    get_oid() {
        return static_cast<integer>(oid::interval);
    }
    static void to_binary(const value_type &iv, std::vector<byte> &buffer);
    /// `infinity` and `-infinity` for the values PostgreSQL 17 spells so: the three fields at their ends, on one side.
    static std::string to_text(const value_type &iv);
    static value_type  from_binary(std::span<const byte> buffer);
    static value_type  from_text(const std::string &);
};

/**
 * @brief bytea converter for std::vector<std::byte>.
 *
 * The generic primary template only matches std::vector<byte> (== std::vector<char>);
 * std::byte is a distinct type, so without this as<std::vector<std::byte>>() would hit
 * the unsupported-type fallback and silently return an empty vector. PostgreSQL bytea
 * is raw bytes: the result value carries no length prefix; a parameter is length-prefixed.
 */
template <>
struct TypeConverter<std::vector<std::byte>> {
    using value_type = std::vector<std::byte>;

    static integer
    get_oid() {
        return static_cast<integer>(oid::bytea);
    }

    static void to_binary(const value_type &v, std::vector<byte> &buffer);

    static value_type from_binary(std::span<const byte> buffer);

    static value_type  from_text(const std::string &text);
    static std::string to_text(const value_type &v);
};

// ============================================================================
// One-dimensional array result decoding (std::vector<T>)
// ============================================================================

/**
 * @brief The element type of an array converter, with SQL NULL made explicit.
 * @details `std::vector<T>` cannot hold a NULL element; `std::vector<std::optional<T>>` can. The
 *          decoder is written once over `Elem` and asks this trait which of the two it is.
 */
template <typename Elem>
struct pg_array_elem {
    using inner                    = Elem;
    static constexpr bool nullable = false;
};
template <typename T>
struct pg_array_elem<std::optional<T>> {
    using inner                    = T;
    static constexpr bool nullable = true;
};

/// True for the vectors the module reads an array column into: `std::vector<T>` and `std::vector<std::optional<T>>`, T one of
/// the element types below. A vector of octets is a bytea.
template <typename T>
inline constexpr bool is_pg_array_v = false;
template <typename Elem>
inline constexpr bool is_pg_array_v<std::vector<Elem>> = [] {
    using inner = typename pg_array_elem<Elem>::inner;
    return std::is_same_v<inner, bool> || std::is_same_v<inner, smallint> || std::is_same_v<inner, integer> || std::is_same_v<inner, bigint>
           || std::is_same_v<inner, other_long> || std::is_floating_point_v<inner> || std::is_same_v<inner, std::string>
           || std::is_same_v<inner, qb::uuid> || std::is_same_v<inner, qb::wall_time> || std::is_same_v<inner, numeric>
           || std::is_same_v<inner, qb::json> || std::is_same_v<inner, qb::jsonb>;
}();

template <typename T>
inline constexpr bool is_duration_v = false;
template <typename Rep, typename Period>
inline constexpr bool is_duration_v<std::chrono::duration<Rep, Period>> = true;

/// True for the types the module encodes itself: each of its encoders appends, whatever the buffer holds before. The converter a
/// program writes for a type of its own is always given an empty buffer, as it was before the module's own went without one.
template <typename T>
inline constexpr bool appends_in_place_v =
    is_pg_fixed_v<T> || is_pg_array_v<T> || is_duration_v<T> || std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>
    || std::is_same_v<T, bytea> || std::is_same_v<T, std::vector<byte>> || std::is_same_v<T, std::vector<std::byte>>
    || std::is_same_v<T, qb::uuid> || std::is_same_v<T, qb::wall_time> || std::is_same_v<T, qb::date> || std::is_same_v<T, qb::time_of_day>
    || std::is_same_v<T, qb::time_of_day_tz> || std::is_same_v<T, qb::calendar_interval> || std::is_same_v<T, numeric>
    || std::is_same_v<T, qb::json> || std::is_same_v<T, qb::jsonb>;
template <typename T>
inline constexpr bool appends_in_place_v<std::optional<T>> = appends_in_place_v<T>;

/// Appends a value as its converter encodes it, its length first.
template <typename T>
void
append_value(std::vector<byte> &buffer, const T &value) {
    if constexpr (appends_in_place_v<T>) {
        TypeConverter<T>::to_binary(value, buffer);
    } else {
        std::vector<byte> field;
        TypeConverter<T>::to_binary(value, field);
        buffer.insert(buffer.end(), field.begin(), field.end());
    }
}

/**
 * @brief The types of column whose binary value a @p T is read from; empty when a T reads any column.
 *
 * The one place that says it, for a column and for the elements of an array (Huly QB-1284). An integer is read from every
 * integer, within its range, and a floating-point type from every number; any other type from the columns that hold its
 * values. A `qb::uuid` is also read from a bytea of sixteen octets, a `qb::json` from a bytea that is its text.
 * `std::string` and the vectors of octets read any column's octets, as the text says in readme/results.md.
 */
template <typename T>
[[nodiscard]] constexpr auto
binary_columns_of() noexcept {
    if constexpr (std::is_same_v<T, smallint> || std::is_same_v<T, integer> || std::is_same_v<T, bigint> || std::is_same_v<T, other_long>)
        return std::array{oid::int4, oid::int8, oid::int2};
    else if constexpr (std::is_floating_point_v<T>)
        return std::array{oid::float8, oid::float4, oid::numeric, oid::int4, oid::int8, oid::int2};
    else if constexpr (std::is_same_v<T, bool>)
        return std::array{oid::boolean};
    else if constexpr (std::is_same_v<T, qb::uuid>)
        return std::array{oid::uuid, oid::bytea};
    else if constexpr (std::is_same_v<T, numeric>)
        return std::array{oid::numeric};
    else if constexpr (std::is_same_v<T, qb::json>)
        return std::array{oid::json, oid::bytea};
    else if constexpr (std::is_same_v<T, qb::jsonb>)
        return std::array{oid::jsonb};
    else if constexpr (std::is_same_v<T, qb::wall_time>)
        return std::array{oid::timestamptz, oid::timestamp};
    else if constexpr (std::is_same_v<T, qb::date>)
        return std::array{oid::date};
    else if constexpr (std::is_same_v<T, qb::time_of_day>)
        return std::array{oid::time};
    else if constexpr (std::is_same_v<T, qb::time_of_day_tz>)
        return std::array{oid::timetz};
    else if constexpr (std::is_same_v<T, qb::calendar_interval> || is_duration_v<T>)
        return std::array{oid::interval};
    else if constexpr (is_pg_array_v<T>)
        return std::array{oid::int4_array,   oid::int8_array, oid::text_array,    oid::boolean_array,     oid::int2_array, oid::float4_array,
                          oid::float8_array, oid::uuid_array, oid::numeric_array, oid::timestamptz_array, oid::json_array, oid::jsonb_array};
    else
        return std::array<oid, 0>{};
}

/// Throws `error::field_type_mismatch` for a value of type @p column that is not read as the type asked for, which reads
/// @p accepted. Returns for a type the module never asks for in binary, which is read as it came; @p element: the type is that
/// of an array's elements.
void refuse_binary_column(std::string_view what, oid column, std::span<const oid> accepted, bool element);

/// Refuses the binary value of a column, or of an array's elements, of a type a @p T is not read from.
template <typename T, bool Element = false>
void
check_binary_column(std::string_view const what, oid const column) {
    static constexpr auto accepted = binary_columns_of<T>();
    if constexpr (accepted.size() != 0) {
        if (!std::apply([column](auto const... type) { return ((type == column) || ...); }, accepted)) [[unlikely]]
            refuse_binary_column(what, column, accepted, Element);
    }
}

/// A floating-point value from the binary value of any numeric column, or of an array's element, by the type it has.
template <typename T>
T
read_floating(std::string_view const what, oid const column, std::span<const byte> const value) {
    static ParamUnserializer unserializer;
    switch (column) {
        case oid::float4:
            return static_cast<T>(unserializer.read_float(value));
        case oid::float8:
            return static_cast<T>(unserializer.read_double(value));
        case oid::int2:
            return static_cast<T>(unserializer.read_smallint(value));
        case oid::int4:
            return static_cast<T>(unserializer.read_integer(value));
        case oid::int8:
            return static_cast<T>(unserializer.read_bigint(value));
        case oid::numeric: {
            // The decoder writes one canonical number ("NaN" and "Infinity" included): parsed whole, or not at all.
            const std::string number = decode_pg_numeric(value.data(), value.size());
            const auto        parsed = qb::to_number<double>(number);
            if (!parsed)
                throw error::client_error(std::string(what) + ": NUMERIC value '" + number
                                          + "' could not be decoded as a floating-point number");
            return static_cast<T>(*parsed);
        }
        default:
            throw error::field_type_mismatch(std::string(what) + " is of type OID " + std::to_string(static_cast<int>(column))
                                             + ", which is no number");
    }
}

/**
 * @brief Decode a PostgreSQL binary array (value bytes, no length prefix) into a
 *        flat std::vector<Elem>.
 *
 * Wire layout, all big-endian: int32 ndim, int32 flags (has-null), int32 element
 * OID, then per dimension { int32 size, int32 lower_bound }, then each element as
 * { int32 length (-1 = NULL), value bytes }.
 *
 * Fail-loud, like every other converter of the module (Huly QB-109). Until 3.2 this decoder
 * was the one place that answered a question it could not answer with a plausible value:
 *   - a NULL element became a DEFAULT-CONSTRUCTED `Elem` (`{1,NULL,3}` read as `{1,0,3}`);
 *     it now throws `error::value_is_null` unless `Elem` is `std::optional<T>`, where it is
 *     `std::nullopt` -- the same rule `field::as<T>()` applies to a NULL column;
 *   - a multi-dimensional array was FLATTENED row-major (`{{1,2},{3,4}}` read as `{1,2,3,4}`,
 *     its shape lost without a word); it now throws `error::field_type_mismatch`;
 *   - a malformed value (a truncated header, a negative dimension, an element running past
 *     the buffer) returned an EMPTY or PARTIAL vector; it now throws `error::client_error`.
 * An element is read by the type the header gives it, under the rule of a column (binary_columns_of): any number as a
 * floating-point `Elem`, any integer as an integer one within its range, `error::field_type_mismatch` for another type.
 * An empty array (`'{}'`, sent as ndim = 0) is the one empty result.
 */
template <typename Elem>
std::vector<Elem>
decode_pg_array(std::span<const byte> buffer) {
    using traits = pg_array_elem<Elem>;
    using inner  = typename traits::inner;
    std::vector<Elem> result;
    auto              rd32 = [](const byte *p) -> std::int32_t {
        std::int32_t be;
        std::memcpy(&be, p, sizeof(be));
        return qb::endian::from_big_endian(be);
    };
    auto malformed = [](const char *what) {
        throw error::client_error(std::string("malformed array binary value: ") + what);
    };

    const std::size_t size = buffer.size();
    if (size < 12) // ndim + flags + element_oid
        malformed("header shorter than 12 bytes");
    const byte        *p    = buffer.data();
    const std::int32_t ndim = rd32(p + 0);
    // p+4 = has-null flags, implied by Elem; p+8 = the type of every element.
    const oid element = static_cast<oid>(rd32(p + 8));
    check_binary_column<inner, true>("an array's element", element);
    if (ndim < 0)
        malformed("negative dimension count");
    if (ndim == 0)
        return result; // '{}': PostgreSQL sends an empty array as zero-dimensional
    if (ndim > 1)
        throw error::field_type_mismatch(std::to_string(ndim)
                                         + "-dimensional array cannot be read into a flat std::vector; "
                                           "multi-dimensional arrays are not supported -- read the column as text "
                                           "(as<std::string>()) or unnest it in SQL");

    std::size_t off = 12;
    if (off + 8 > size)
        malformed("truncated dimension header");
    const std::int32_t dim_size = rd32(p + off);
    off += 8; // dim size + lower bound
    if (dim_size < 0)
        malformed("negative dimension size");
    // Each element costs at least its 4-byte length: a count past that is not a real array.
    if (static_cast<std::size_t>(dim_size) > (size - off) / 4)
        malformed("dimension size exceeds the value");
    result.reserve(static_cast<std::size_t>(dim_size));

    for (std::int32_t e = 0; e < dim_size; ++e) {
        if (off + 4 > size)
            malformed("truncated element length");
        const std::int32_t elem_len = rd32(p + off);
        off += 4;
        if (elem_len == -1) {
            if constexpr (traits::nullable) {
                result.emplace_back(std::nullopt);
                continue;
            } else {
                throw error::value_is_null("array element " + std::to_string(e) + " (read the column as std::vector<std::optional<T>>)");
            }
        }
        if (elem_len < 0)
            malformed("negative element length");
        if (off + static_cast<std::size_t>(elem_len) > size)
            malformed("truncated element value");
        const byte *ev = p + off;
        if constexpr (std::is_same_v<inner, std::string> || std::is_same_v<inner, std::string_view>) {
            // The view form borrows the input buffer for synchronous text projection.
            result.emplace_back(inner(reinterpret_cast<const char *>(ev), static_cast<std::size_t>(elem_len)));
        } else if constexpr (std::is_floating_point_v<inner>) {
            result.emplace_back(
                read_floating<inner>("an array's element", element, std::span<const byte>(ev, static_cast<std::size_t>(elem_len))));
        } else {
            // Element value carries no length prefix -- exactly the contract the
            // scalar from_binary decoders expect.
            result.emplace_back(TypeConverter<inner>::from_binary(std::span<const byte>(ev, static_cast<std::size_t>(elem_len))));
        }
        off += static_cast<std::size_t>(elem_len);
    }
    if (off != size)
        malformed("trailing bytes after the last element");
    return result;
}

/**
 * @brief Append a std::vector<Elem> to @p buffer as a PostgreSQL binary array, its length first. The inverse of
 *        decode_pg_array, for a parameter (`ParamSerializer`) and for the converters below.
 *        An `Elem` of `std::optional<T>` writes a NULL element as the -1 length and
 *        raises the has-null flag (Huly QB-109).
 */
template <typename Elem>
void
append_pg_array(std::vector<byte> &buffer, const std::vector<Elem> &vec) {
    using traits = pg_array_elem<Elem>;
    using inner  = typename traits::inner;
    // resize() then memcpy(), as append_field() does, not insert(end(), p, p + N): GCC 13 at -O3 mis-computes the
    // extent of the range-insert's reallocation over a vector it has tracked from empty, and says so with
    // -Wstringop-overflow, an error in every test and benchmark target.
    const auto put = [](byte *to, std::int32_t value) {
        const std::int32_t be = qb::endian::to_big_endian(value);
        std::memcpy(to, &be, sizeof(be));
        return to + sizeof(be);
    };
    bool has_null = false;
    if constexpr (traits::nullable)
        for (const Elem &e : vec)
            has_null = has_null || !e.has_value();
    const std::size_t at   = buffer.size(); // of the length, known once the elements are written
    constexpr auto    head = 6 * sizeof(std::int32_t);
    if constexpr (is_pg_fixed_v<inner>) {
        using wire = decltype(pg_fixed(inner{}));
        buffer.resize(at + head + vec.size() * (sizeof(std::int32_t) + sizeof(wire)));
        byte *to = buffer.data() + at + head;
        for (const Elem &e : vec) {
            wire value{};
            if constexpr (traits::nullable) {
                if (!e.has_value()) {
                    to = put(to, -1); // SQL NULL element
                    continue;
                }
                value = pg_fixed(*e);
            } else
                value = pg_fixed(static_cast<inner>(e));
            to = put(to, sizeof(wire));
            std::memcpy(to, &value, sizeof(value));
            to += sizeof(value);
        }
        buffer.resize(static_cast<std::size_t>(to - buffer.data())); // a NULL element took its length alone
    } else {
        buffer.resize(at + head);
        for (const Elem &e : vec) {
            if constexpr (traits::nullable) {
                if (e.has_value())
                    append_value<inner>(buffer, *e);
                else
                    put(append_field(buffer, 0) - sizeof(std::int32_t), -1); // SQL NULL element
            } else
                append_value<inner>(buffer, e);
        }
    }
    byte *to = put(buffer.data() + at, checked_param_length(buffer.size() - at - sizeof(std::int32_t)));
    to       = put(to, 1);                                     // ndim (1-D)
    to       = put(to, has_null ? 1 : 0);                      // has-null flags
    to       = put(to, TypeConverter<inner>::get_oid());       // element OID
    to       = put(to, static_cast<std::int32_t>(vec.size())); // dimension size
    put(to, 1);                                                // lower bound
}

/// The value bytes of that array alone, without the length before them.
template <typename Elem>
std::vector<byte>
encode_pg_array(const std::vector<Elem> &vec) {
    std::vector<byte> field;
    append_pg_array(field, vec);
    field.erase(field.begin(), field.begin() + sizeof(integer));
    return field;
}

/**
 * @brief Parse a PostgreSQL array literal (the TEXT format of an array column) into a flat
 *        std::vector<Elem> (Huly QB-109).
 *
 * The grammar `array_out` produces and `array_in` accepts, one dimension deep: an optional
 * `[lo:hi]=` dimension decoration, `{`, elements separated by `,`, `}`. An element is either
 * quoted -- `"..."`, with `\"` and `\\` escapes -- or bare, in which case it ends at the next
 * `,` or `}` and the bare word `NULL` (any case) is SQL NULL; `{}` is the empty array. Elements
 * are handed to the scalar `TypeConverter<T>::from_text`, so a bare `t` is a boolean, `1.5` a
 * double, and a quoted string keeps its bytes. Until 3.2 this was a stub returning an empty
 * vector: a column read through the simple query protocol (text format) came back as `{}`
 * whatever it held, without a word.
 *
 * Fail-loud like the binary decoder: a NULL element into a non-optional `Elem` throws
 * `error::value_is_null`, a nested `{` (a multi-dimensional literal) throws
 * `error::field_type_mismatch`, anything else that is not the grammar throws
 * `error::client_error`.
 */
template <typename Elem>
std::vector<Elem>
parse_pg_array_text(const std::string &text) {
    using traits = pg_array_elem<Elem>;
    using inner  = typename traits::inner;
    std::vector<Elem> result;
    auto              malformed = [&text](const char *what) {
        throw error::client_error(std::string("malformed array literal '") + text + "': " + what);
    };
    std::size_t i       = 0;
    const auto  n       = text.size();
    auto        skip_ws = [&] {
        while (i < n && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r'))
            ++i;
    };
    skip_ws();
    if (i < n && text[i] == '[') { // dimension decoration: [lo:hi]=  (one dimension only)
        const auto eq = text.find('=', i);
        if (eq == std::string::npos)
            malformed("dimension decoration without '='");
        if (text.find(']', i) == std::string::npos || text.find("][", i) < eq)
            malformed("multi-dimensional decoration");
        i = eq + 1;
        skip_ws();
    }
    if (i >= n || text[i] != '{')
        malformed("expected '{'");
    ++i;
    skip_ws();
    if (i < n && text[i] == '}') {
        ++i;
        skip_ws();
        if (i != n)
            malformed("trailing characters after '}'");
        return result; // '{}'
    }
    auto push_value = [&](const std::string &item) {
        if constexpr (std::is_same_v<inner, std::string>)
            result.emplace_back(item);
        else
            result.emplace_back(TypeConverter<inner>::from_text(item));
    };
    for (;;) {
        skip_ws();
        if (i >= n)
            malformed("unterminated literal");
        if (text[i] == '{')
            throw error::field_type_mismatch("multi-dimensional array literal cannot be read into a flat std::vector; "
                                             "multi-dimensional arrays are not supported -- read the column as text "
                                             "(as<std::string>()) or unnest it in SQL");
        if (text[i] == '"') {
            std::string item;
            ++i;
            for (;;) {
                if (i >= n)
                    malformed("unterminated quoted element");
                const char c = text[i++];
                if (c == '\\') {
                    if (i >= n)
                        malformed("dangling backslash");
                    item += text[i++];
                } else if (c == '"') {
                    break;
                } else {
                    item += c;
                }
            }
            push_value(item);
        } else {
            std::size_t j = i;
            while (j < n && text[j] != ',' && text[j] != '}')
                ++j;
            std::string item = text.substr(i, j - i);
            while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
                item.pop_back();
            i = j;
            if (item.empty())
                malformed("empty unquoted element");
            // `array_in` rejects whitespace inside a bare element (`{1 2}`); the scalar parsers
            // would read the prefix and drop the rest, which is the one answer a literal that
            // is not the grammar must not get.
            if (item.find(' ') != std::string::npos || item.find('\t') != std::string::npos)
                malformed("whitespace inside an unquoted element (quote it)");
            std::string upper = item;
            for (auto &c : upper)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (upper == "NULL") {
                if constexpr (traits::nullable)
                    result.emplace_back(std::nullopt);
                else
                    throw error::value_is_null("array element " + std::to_string(result.size())
                                               + " (read the column as std::vector<std::optional<T>>)");
            } else {
                push_value(item);
            }
        }
        skip_ws();
        if (i >= n)
            malformed("unterminated literal");
        if (text[i] == ',') {
            ++i;
            continue;
        }
        if (text[i] == '}') {
            ++i;
            break;
        }
        malformed("expected ',' or '}' after an element");
    }
    skip_ws();
    if (i != n)
        malformed("trailing characters after '}'");
    return result;
}

/**
 * @brief Append `text` to `out` as a quoted PostgreSQL array element: `"`, the text with every
 *        `\` and `"` escaped by a `\`, then `"`.
 * @details Written through a pointer into room sized for the worst case (every byte escaped),
 *          then trimmed: no call per escaped byte, no branch per byte (Huly QB-1087).
 */
inline void
append_pg_array_quoted(std::string &out, std::string_view text) {
    const std::size_t at = out.size();
    out.resize(at + 2 * text.size() + 2);
    char *p = out.data() + at;
    *p++    = '"';
    for (const char c : text) {
        *p = '\\'; // kept only before a byte that needs it: no branch per byte
        p += static_cast<std::size_t>((c == '"') | (c == '\\'));
        *p++ = c;
    }
    *p++ = '"';
    out.resize(static_cast<std::size_t>(p - out.data()));
}

/**
 * @brief Append a present element of a typed array parameter to `out`.
 *        The binary TEXT and VARCHAR projections in results::json() use PostgreSQL's
 *        conditional quoting instead.
 * @details Every string element is quoted (with `\` and `"` escaped), so it round-trips
 *          whatever it holds. Timestamp and JSON/JSONB text is quoted too: their whitespace,
 *          delimiters and JSON `null` are element content, not array syntax; a timestamp's
 *          text holds nothing to escape. UUID, timestamp and NUMERIC text is written in place.
 *          Floats share the scalar writer and append directly from its stack buffer.
 */
template <typename T>
void
append_pg_array_element(std::string &out, const T &value) {
    if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>) {
        append_pg_array_quoted(out, value);
    } else if constexpr (std::is_same_v<T, qb::wall_time>) {
        out += '"';
        TypeConverter<qb::wall_time>::append_text(out, value);
        out += '"';
    } else if constexpr (std::is_same_v<T, qb::json> || std::is_same_v<T, qb::jsonb>) {
        append_pg_array_quoted(out, TypeConverter<T>::to_text(value));
    } else if constexpr (std::is_same_v<T, numeric>) {
        out += value.str();
    } else if constexpr (std::is_same_v<T, qb::uuid>) {
        TypeConverter<qb::uuid>::append_text(out, value);
    } else if constexpr (std::is_floating_point_v<T>) {
        char buf[64];
        out += pg_float_text(value, buf);
    } else {
        out += TypeConverter<T>::to_text(value);
    }
}

/**
 * @brief Append the PostgreSQL text of one present binary array element of type `T` (value
 *        bytes, no length prefix) to `out`: `append_pg_array_element(out, TypeConverter<T>::from_binary(value))`,
 *        without a typed value where it would only be formatted again -- a TEXT element is its
 *        bytes, a NUMERIC one is decoded straight into `out` (Huly QB-1087).
 */
template <typename T>
void
append_pg_binary_element(std::string &out, std::span<const byte> value) {
    if constexpr (std::is_same_v<T, std::string>) {
        append_pg_array_quoted(out, std::string_view(value.data(), value.size()));
    } else if constexpr (std::is_same_v<T, numeric>) {
        TypeConverter<numeric>::append_text_from_binary(out, value);
    } else {
        append_pg_array_element(out, TypeConverter<T>::from_binary(value));
    }
}

/**
 * @brief Render a std::vector<Elem> as a PostgreSQL array literal, the inverse of
 *        parse_pg_array_text (Huly QB-109): `{1,2,3}`, `{"a b","c\"d",NULL}`, `{}`. Each present
 *        element is written by append_pg_array_element; a `std::nullopt` element is `NULL`.
 */
template <typename Elem>
std::string
render_pg_array_text(const std::vector<Elem> &vec) {
    using traits = pg_array_elem<Elem>;
    std::string out;
    out.reserve(2 + vec.size() * 8);
    out += '{';
    bool first = true;
    for (const Elem &e : vec) {
        if (!first)
            out += ',';
        first = false;
        if constexpr (traits::nullable) {
            if (!e.has_value()) {
                out.append("NULL", 4);
                continue;
            }
            append_pg_array_element(out, *e);
        } else {
            append_pg_array_element(out, e);
        }
    }
    out += '}';
    return out;
}

/**
 * @brief Result/param converter for one-dimensional PostgreSQL arrays, for both
 *        `std::vector<ELEM>` and `std::vector<std::optional<ELEM>>` (the latter is how a
 *        column whose array can hold NULL elements is read and bound, Huly QB-109).
 *
 * `from_binary` decodes the binary result (arrays are requested in binary),
 * `from_text` the text one (the simple query protocol). `to_binary` appends the array, as
 * ParamSerializer::add_vector does for a parameter. Restricted to non-byte element types so std::vector<byte>/std::vector<char>
 * stay on the bytea path.
 */
#define QB_PG_DEFINE_ARRAY_CONVERTER_FOR(VEC, ELEM, ARRAY_OID)        \
    template <>                                                       \
    struct TypeConverter<VEC> {                                       \
        using value_type = VEC;                                       \
        static integer                                                \
        get_oid() {                                                   \
            return (ARRAY_OID);                                       \
        }                                                             \
        static void                                                   \
        to_binary(const value_type &vec, std::vector<byte> &buffer) { \
            append_pg_array<ELEM>(buffer, vec);                       \
        }                                                             \
        static value_type                                             \
        from_binary(std::span<const byte> buffer) {                   \
            return decode_pg_array<ELEM>(buffer);                     \
        }                                                             \
        static value_type                                             \
        from_text(const std::string &text) {                          \
            return parse_pg_array_text<ELEM>(text);                   \
        }                                                             \
        static std::string                                            \
        to_text(const value_type &vec) {                              \
            return render_pg_array_text<ELEM>(vec);                   \
        }                                                             \
    };
#define QB_PG_DEFINE_ARRAY_CONVERTER(ELEM, ARRAY_OID)                    \
    QB_PG_DEFINE_ARRAY_CONVERTER_FOR(std::vector<ELEM>, ELEM, ARRAY_OID) \
    QB_PG_DEFINE_ARRAY_CONVERTER_FOR(std::vector<std::optional<ELEM>>, std::optional<ELEM>, ARRAY_OID)

QB_PG_DEFINE_ARRAY_CONVERTER(bool, 1000)     // boolean[]
QB_PG_DEFINE_ARRAY_CONVERTER(smallint, 1005) // int2[]
QB_PG_DEFINE_ARRAY_CONVERTER(integer, 1007)  // int4[]
QB_PG_DEFINE_ARRAY_CONVERTER(bigint, 1016)   // int8[]
QB_PG_DEFINE_ARRAY_CONVERTER(other_long, sizeof(other_long) == sizeof(integer) ? 1007 : 1016)
QB_PG_DEFINE_ARRAY_CONVERTER(float, 1021)       // float4[]
QB_PG_DEFINE_ARRAY_CONVERTER(double, 1022)      // float8[]
QB_PG_DEFINE_ARRAY_CONVERTER(std::string, 1009) // text[]
QB_PG_DEFINE_ARRAY_CONVERTER(qb::uuid, static_cast<integer>(oid::uuid_array))
QB_PG_DEFINE_ARRAY_CONVERTER(qb::wall_time, static_cast<integer>(oid::timestamptz_array))
QB_PG_DEFINE_ARRAY_CONVERTER(numeric, static_cast<integer>(oid::numeric_array))
QB_PG_DEFINE_ARRAY_CONVERTER(qb::json, static_cast<integer>(oid::json_array))
QB_PG_DEFINE_ARRAY_CONVERTER(qb::jsonb, static_cast<integer>(oid::jsonb_array))

#undef QB_PG_DEFINE_ARRAY_CONVERTER
#undef QB_PG_DEFINE_ARRAY_CONVERTER_FOR

/// Append a binary TIME or TIMETZ for results::json(), including array elements.
void append_pg_time(std::string &out, std::span<const byte> buffer, bool with_zone);

/// Append a binary INTERVAL in the default postgres style, quoting spaces inside an array.
void append_pg_interval(std::string &out, std::span<const byte> buffer, bool array_element);

} // namespace qb::pg::detail
