/**
 * @file type_converter.cpp
 * @brief Out-of-line definitions for the QB PostgreSQL type conversion system
 *
 * This file holds the non-template, non-trivial member and free-function bodies
 * of the type conversion layer declared in type_converter.h. The header keeps
 * the templates, constexpr/trivial accessors and the public declarations; the
 * substantial wire-format codecs (binary/text serialization and parsing for the
 * fully-specialized converters, plus the NUMERIC limb codec) live here so that
 * including the header does not pull these bodies into every translation unit.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
// Conservatively retain the public path for preconfigured or modified JSON builds.
#if defined(JSON_ASSERT) || defined(JSON_PRIVATE_UNLESS_TESTED) || defined(NLOHMANN_JSON_NAMESPACE) || defined(NLOHMANN_JSON_NAMESPACE_BEGIN) \
    || defined(NLOHMANN_JSON_NAMESPACE_END) || defined(JSON_NOEXCEPTION) || defined(JSON_NO_IO) || defined(JSON_THROW_USER)                   \
    || defined(JSON_TRY_USER) || defined(JSON_CATCH_USER) || defined(JSON_INTERNAL_CATCH_USER) || defined(JSON_TESTS_PRIVATE)                 \
    || defined(JSON_USE_SIMDUTF) || defined(JSON_STRICT_NUL_HANDLING)                                                                         \
    || (defined(JSON_USE_IMPLICIT_CONVERSIONS) && JSON_USE_IMPLICIT_CONVERSIONS != 1)                                                         \
    || (defined(JSON_USE_LEGACY_DISCARDED_VALUE_COMPARISON) && JSON_USE_LEGACY_DISCARDED_VALUE_COMPARISON != 0)                               \
    || (defined(JSON_DISABLE_ENUM_SERIALIZATION) && JSON_DISABLE_ENUM_SERIALIZATION != 0)                                                     \
    || (defined(NLOHMANN_JSON_NAMESPACE_NO_VERSION) && NLOHMANN_JSON_NAMESPACE_NO_VERSION != 0)
#define QBM_PGSQL_JSONB_CUSTOM_JSON_CONFIG 1
#else
#define QBM_PGSQL_JSONB_CUSTOM_JSON_CONFIG 0
#endif

#include "./type_converter.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// Audited upstream releases only; a newer patch or minor keeps the public path.
#if NLOHMANN_JSON_VERSION_MAJOR == 3                                                                                  \
    && ((NLOHMANN_JSON_VERSION_MINOR == 11                                                                            \
         && (NLOHMANN_JSON_VERSION_PATCH == 0 || NLOHMANN_JSON_VERSION_PATCH == 1 || NLOHMANN_JSON_VERSION_PATCH == 2 \
             || NLOHMANN_JSON_VERSION_PATCH == 3))                                                                    \
        || (NLOHMANN_JSON_VERSION_MINOR == 12 && NLOHMANN_JSON_VERSION_PATCH == 0))
#define QBM_PGSQL_JSONB_AUDITED_VERSION 1
#else
#define QBM_PGSQL_JSONB_AUDITED_VERSION 0
#endif

// Position metadata needs public parse's lexer. Other unreviewed configurations
// and QBM_PGSQL_JSONB_FORCE_PUBLIC (for a modified dependency) also stay public.
#if QBM_PGSQL_JSONB_AUDITED_VERSION && !QBM_PGSQL_JSONB_CUSTOM_JSON_CONFIG                                                         \
    && (!defined(QBM_PGSQL_JSONB_FORCE_PUBLIC) || QBM_PGSQL_JSONB_FORCE_PUBLIC == 0)                                               \
    && (!defined(JSON_DIAGNOSTIC_POSITIONS) || JSON_DIAGNOSTIC_POSITIONS == 0) && (JSON_DIAGNOSTICS == 0 || JSON_DIAGNOSTICS == 1) \
    && (!defined(JSON_USE_IMPLICIT_CONVERSIONS) || JSON_USE_IMPLICIT_CONVERSIONS == 1)                                             \
    && (!defined(JSON_USE_LEGACY_DISCARDED_VALUE_COMPARISON) || JSON_USE_LEGACY_DISCARDED_VALUE_COMPARISON == 0)                   \
    && (!defined(NLOHMANN_JSON_NAMESPACE_NO_VERSION) || NLOHMANN_JSON_NAMESPACE_NO_VERSION == 0)
#define QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS 1
#else
#define QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS 0
#endif

#if QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
#include <optional>
#endif
#include <qb/system/parse.h> // qb::to_number (locale-free, throw-free string->number)
#include <qb/utility/branch_hints.h>

namespace qb::pg::detail {

// ============================================================================
// TypeConverter<qb::uuid>
// ============================================================================

void
TypeConverter<qb::uuid>::to_binary(const qb::uuid &value, std::vector<byte> &buffer) {
    // PostgreSQL UUID binary format: 4-byte length prefix (16) + 16 raw bytes
    write_integer(buffer, 16);
    const auto &uuid_bytes = value.as_bytes();
    for (size_t i = 0; i < 16; ++i) {
        buffer.push_back(static_cast<byte>(uuid_bytes[i]));
    }
}

qb::uuid
TypeConverter<qb::uuid>::from_binary(std::span<const byte> buffer) {
    // Wire / typreceive: 16 raw bytes (uuid_recv). Some paths include a 4-byte
    // length prefix before the 16 bytes — check the unambiguous case first.
    std::array<uint8_t, 16> uuid_bytes;

    if (buffer.size() == 16) {
        for (size_t i = 0; i < 16; ++i) {
            uuid_bytes[i] = static_cast<uint8_t>(buffer[i]);
        }
        return qb::uuid(uuid_bytes);
    }

    if (buffer.size() < 4 + 16) {
        throw std::runtime_error("Buffer too small for UUID");
    }

    for (size_t i = 0; i < 16; ++i) {
        uuid_bytes[i] = static_cast<uint8_t>(buffer[i + 4]);
    }

    return qb::uuid(uuid_bytes);
}

qb::uuid
TypeConverter<qb::uuid>::from_text(const std::string &text) {
    auto uuid_result = qb::uuid::from_string(text);
    if (!uuid_result) {
        throw error::client_error("Invalid UUID format");
    }
    return uuid_result.value();
}

// ============================================================================
// TypeConverter<qb::wall_time>
// ============================================================================

namespace {

/// Write "YYYY-MM-DD" at @p out, as PostgreSQL does: the year with four digits or as many as it has, counted back from the year 1
/// where the day is before it, which @p before says. Returns the end. At most 26 characters.
char *
put_civil_day(char *out, std::int64_t days_since_epoch, bool &before) noexcept {
    const auto day = qb::detail::civil_from_days(days_since_epoch);
    before         = day.year <= 0;
    out            = qb::detail::put_year(out, before ? 1 - day.year : day.year);
    *out++         = '-';
    out            = qb::detail::put_two(out, day.month);
    *out++         = '-';
    return qb::detail::put_two(out, day.day);
}

/// Append "YYYY-MM-DD[ BC]".
void
append_civil_day(std::string &out, std::int64_t days_since_epoch) {
    char       text[32];
    bool       before = false;
    const auto end    = put_civil_day(text, days_since_epoch, before);
    out.append(text, static_cast<std::size_t>(end - text));
    if (before)
        out += " BC";
}

// A parameter keeps its six places. A result ends at the last significant digit.
char *
put_clock(char *p, std::uint64_t secs, unsigned micros, bool trim) {
    // An interval can have ten digits of hours. A time of day always has two.
    const auto hours = secs / 3600;
    p                = hours < 100 ? qb::detail::put_two(p, static_cast<unsigned>(hours)) : std::to_chars(p, p + 10, hours).ptr;
    *p++             = ':';
    p                = qb::detail::put_two(p, static_cast<unsigned>(secs / 60 % 60));
    *p++             = ':';
    p                = qb::detail::put_two(p, static_cast<unsigned>(secs % 60));
    if (micros) {
        *p++ = '.';
        p    = qb::detail::put_two(p, micros / 10000);
        p    = qb::detail::put_two(p, micros / 100 % 100);
        p    = qb::detail::put_two(p, micros % 100);
        if (trim)
            while (p[-1] == '0')
                --p;
    }
    return p;
}

/// Append "YYYY-MM-DD HH:MM:SS[.ffffff][+00][ BC]" for the instant @p micros, below a second, after the second @p unix_secs; "+00"
/// when @p with_zone.
void
append_instant(std::string &out, std::int64_t unix_secs, std::int64_t micros, bool with_zone, bool trim = false) {
    std::int64_t days = unix_secs / 86400;
    std::int64_t secs = unix_secs % 86400;
    if (secs < 0) { // the day that contains it, not the one after
        secs += 86400;
        --days;
    }
    const auto of_day = static_cast<unsigned>(secs);
    char       text[64];
    bool       before = false;
    char      *p      = put_civil_day(text, days, before);
    *p++              = ' ';
    p                 = put_clock(p, of_day, static_cast<unsigned>(micros), trim);
    if (with_zone) {
        std::memcpy(p, "+00", 3);
        p += 3;
    }
    if (before) {
        std::memcpy(p, " BC", 3);
        p += 3;
    }
    out.append(text, static_cast<std::size_t>(p - text));
}

/// The number the two digits at @p at spell, or 100 when one of them is no digit.
unsigned
two_digits(const char *at) noexcept {
    const unsigned high = static_cast<unsigned char>(at[0]) - unsigned{'0'};
    const unsigned low  = static_cast<unsigned char>(at[1]) - unsigned{'0'};
    return high > 9 || low > 9 ? 100 : high * 10 + low;
}

/// The three numbers of the date @p text starts with, and @p pos past it.
bool
scan_day_fields(std::string_view text, std::size_t &pos, int &year, int &month, int &day) noexcept {
    // "YYYY-MM-DD", every date but those of a year past 9999, in one step.
    if (text.size() == 10 || (text.size() > 10 && (text[10] < '0' || text[10] > '9'))) {
        const unsigned century = two_digits(text.data()), rest = two_digits(text.data() + 2);
        const unsigned m = two_digits(text.data() + 5), d = two_digits(text.data() + 8);
        if (century < 100 && rest < 100 && m < 100 && d < 100 && text[4] == '-' && text[7] == '-') {
            year  = static_cast<int>(century * 100 + rest);
            month = static_cast<int>(m);
            day   = static_cast<int>(d);
            pos   = 10;
            return true;
        }
    }
    return qb::detail::scan_int_field(text, pos, year) && qb::detail::scan_literal(text, pos, '-')
           && qb::detail::scan_int_field(text, pos, month) && qb::detail::scan_literal(text, pos, '-')
           && qb::detail::scan_int_field(text, pos, day);
}

/// The days from 1970 of the date @p text starts with, "YYYY-MM-DD", whose end goes to @p pos: its year is counted back from the
/// year 1 when the text ends in " BC". None when it is no date.
std::optional<std::int64_t>
scan_civil_day(std::string_view text, std::size_t &pos) noexcept {
    int year = 0, month = 0, day = 0;
    if (!scan_day_fields(text, pos, year, month, day) || month < 1 || month > 12 || day < 1 || day > 31)
        return std::nullopt;
    // The server writes four digits of year at least. Two at the front are the month or the day of another DateStyle:
    // "12-11-0030" is of the year 30, not of the year 12.
    if (year < 100 && text.find('-') < 3)
        return std::nullopt;
    // The year 1 BC is the year 0 of the arithmetic, 2 BC the year -1; before the year 1 BC there is no year 0 BC.
    const bool before = text.ends_with(" BC");
    if (before && year < 1)
        return std::nullopt;
    const std::int64_t civil_year = before ? 1 - static_cast<std::int64_t>(year) : year;
    const std::int64_t days       = qb::detail::days_from_civil(civil_year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    if (day > 28 && qb::detail::civil_from_days(days).day != static_cast<unsigned>(day)) // 30 February
        return std::nullopt;
    return days;
}

/// The microseconds of the fraction at @p pos, 0 where there is none or its point has no digit after it, and @p pos past it. What
/// is below a microsecond is rounded as PostgreSQL rounds it, in a double and to the even one from half way, which can be a whole
/// second. None for more than nine digits: the server writes six at most.
std::optional<std::int64_t>
scan_fraction(std::string_view text, std::size_t &pos) noexcept {
    std::int64_t value = 0;
    if (!qb::detail::scan_literal(text, pos, '.'))
        return value;
    std::size_t digits = 0;
    for (; pos < text.size() && text[pos] >= '0' && text[pos] <= '9'; ++pos)
        if (++digits <= 9)
            value = value * 10 + (text[pos] - '0');
    if (digits > 9)
        return std::nullopt;
    if (digits > 6) {
        constexpr double units[] = {1e7, 1e8, 1e9};
        return static_cast<std::int64_t>(std::rint(static_cast<double>(value) / units[digits - 7] * 1e6));
    }
    for (; digits < 6; ++digits)
        value *= 10;
    return value;
}

/// The microseconds from midnight of what a clock shows. None where PostgreSQL has none: a field past its own end, or a time past
/// 24:00:00, which "23:59:60" is.
std::optional<std::int64_t>
micros_of_day(int hour, int minute, int second, std::int64_t micros) noexcept {
    const std::int64_t total = (static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + second) * 1000000 + micros;
    if (hour < 0 || minute < 0 || minute > 59 || second < 0 || second > 60 || total > std::int64_t{86400} * 1000000)
        return std::nullopt;
    return total;
}

/// The value of a type of @p width bytes: the span itself, or what follows the length to_binary() writes before it. Any other
/// span holds a value of another type, whose first bytes are no @p type.
QB_NOINLINE std::span<const byte>
prefixed_value(std::span<const byte> buffer, std::size_t width, const char *type) {
    integer length = 0;
    if (buffer.size() >= sizeof(length) + width) {
        std::memcpy(&length, buffer.data(), sizeof(length));
        if (qb::endian::from_big_endian(length) == static_cast<integer>(width))
            return buffer.subspan(sizeof(length), width);
    }
    throw error::client_error("a binary value of " + std::to_string(buffer.size()) + " bytes is no PostgreSQL " + type
                              + ": select the column as one (column::" + type + ")");
}

inline std::span<const byte>
fixed_width_value(std::span<const byte> buffer, std::size_t width, const char *type) {
    return buffer.size() == width ? buffer : prefixed_value(buffer, width, type);
}

/// The seconds east of UTC that @p zone spells, whole: "+HH[:MM[:SS]]" or "Z".
std::optional<std::int32_t>
scan_zone(std::string_view zone) noexcept {
    if (zone.size() > 1 && zone.find_first_not_of("0123456789:", 1) != std::string_view::npos)
        return std::nullopt;
    // Two digits of hour at most: the server writes no "+0100", which would be a hundred hours.
    if (zone.size() > 3 && zone[2] != ':' && zone[3] != ':')
        return std::nullopt;
    return qb::parse_utc_offset(zone);
}

/// The time of day @p clock spells, whole, "HH:MM:SS[.ffffff]": read without the zone or the "PM" after it, it is another.
std::optional<qb::time_of_day>
scan_clock(std::string_view clock) noexcept {
    std::size_t pos  = 0;
    int         hour = 0, minute = 0, second = 0;
    // Two digits for each, as PostgreSQL writes every time, in one step.
    const bool     fixed = clock.size() >= 8 && clock[2] == ':' && clock[5] == ':' && (clock.size() == 8 || clock[8] == '.');
    const unsigned h     = fixed ? two_digits(clock.data()) : 100;
    const unsigned m     = fixed ? two_digits(clock.data() + 3) : 100;
    const unsigned s     = fixed ? two_digits(clock.data() + 6) : 100;
    if (h < 100 && m < 100 && s < 100) {
        hour   = static_cast<int>(h);
        minute = static_cast<int>(m);
        second = static_cast<int>(s);
        pos    = 8;
    } else if (!qb::detail::scan_int_field(clock, pos, hour) || !qb::detail::scan_literal(clock, pos, ':')
               || !qb::detail::scan_int_field(clock, pos, minute) || !qb::detail::scan_literal(clock, pos, ':')
               || !qb::detail::scan_int_field(clock, pos, second)) {
        return std::nullopt;
    }
    const auto micros = scan_fraction(clock, pos);
    if (!micros || pos != clock.size())
        return std::nullopt;
    const auto of_day = micros_of_day(hour, minute, second, *micros);
    if (!of_day)
        return std::nullopt;
    return qb::time_of_day::from_micros(*of_day);
}

/// Read @p text again without the blanks a `char(n)` column pads it with; one that has none is no @p type.
template <typename T>
[[nodiscard]] QB_NOINLINE typename TypeConverter<T>::value_type
unpadded(const char *type, const std::string &text) {
    if (!text.ends_with(' '))
        throw error::client_error("Cannot parse " + std::string(type) + " from text: '" + text + "'");
    return TypeConverter<T>::from_text(text.substr(0, text.find_last_not_of(' ') + 1));
}

[[noreturn]] QB_NOINLINE void
throw_unreadable(const char *type, const std::string &text) {
    throw error::client_error("Cannot parse " + std::string(type) + " from text: '" + text + "'");
}

/// The same from what PostgreSQL sends, `infinity` and `-infinity` included.
void
append_timestamp(std::string &out, std::int64_t pg_usecs, bool with_zone, bool trim = false) {
    if (pg_usecs == pg_timestamp_infinity || pg_usecs == pg_timestamp_minus_infinity) {
        out += pg_usecs < 0 ? "-infinity" : "infinity";
        return;
    }
    std::int64_t secs   = pg_usecs / 1000000;
    std::int64_t micros = pg_usecs % 1000000;
    if (micros < 0) { // the second that contains it, not the one after
        micros += 1000000;
        --secs;
    }
    append_instant(out, secs + pg_epoch_usecs / 1000000, micros, with_zone, trim);
}

/// Append a value the wire gives its length: the length, then the octets of @p value, in one insertion.
template <typename Integer>
void
append_sized(std::vector<byte> &buffer, Integer value) {
    const integer length  = qb::endian::to_big_endian(static_cast<integer>(sizeof(value)));
    const Integer network = qb::endian::to_big_endian(value);
    byte          wire[sizeof(length) + sizeof(network)];
    std::memcpy(wire, &length, sizeof(length));
    std::memcpy(wire + sizeof(length), &network, sizeof(network));
    buffer.insert(buffer.end(), wire, wire + sizeof(wire));
}

[[noreturn]] QB_NOINLINE void
throw_no_pg_timestamp(const qb::wall_time &value) {
    throw error::client_error("qb::wall_time " + TypeConverter<qb::wall_time>::to_text(value)
                              + " is before the first timestamp PostgreSQL holds, 4714-11-24 BC: bind the text '-infinity' for no beginning");
}

/// @p value is the timestamp as PostgreSQL writes it.
[[noreturn]] QB_NOINLINE void
throw_no_wall_time(const std::string &value) {
    if (value == "infinity" || value == "-infinity")
        throw error::client_error("PostgreSQL timestamp '" + value
                                  + "' is no instant, and a qb::wall_time holds nothing else: select the column as text "
                                    "(column::text) and read a std::string");
    throw error::client_error("PostgreSQL timestamp '" + value + "' is outside what a qb::wall_time holds on this platform ("
                              + qb::date::from_wall_time(qb::wall_time::min()).to_string() + " to "
                              + qb::date::from_wall_time(qb::wall_time::max()).to_string()
                              + "): select the column as text (column::text) and read a std::string, or as a date (column::date) and read a "
                                "qb::date");
}

} // namespace

// Out of line, and so are the texts of its errors: from_binary() below takes in all it calls, and reads a column's every row.
QB_NOINLINE void
check_wall_time(std::int64_t pg_usecs) {
    if (pg_usecs >= first_wall_usecs - pg_epoch_usecs && pg_usecs <= last_wall_usecs - pg_epoch_usecs)
        return;
    std::string value;
    append_timestamp(value, pg_usecs, true);
    throw_no_wall_time(value);
}

QB_NOINLINE void
throw_malformed_timestamp(std::size_t size) {
    throw std::runtime_error(size < 8 ? "Buffer too small for timestamp" : "Malformed timestamp buffer size");
}

void
append_pg_timestamp(std::string &out, std::span<const byte> buffer, bool with_zone) {
    append_timestamp(out, pg_timestamp_from_binary(buffer), with_zone, true);
}

void
TypeConverter<qb::wall_time>::to_binary(const qb::wall_time &value, std::vector<byte> &buffer) {
    // PostgreSQL timestamptz binary: 4-byte length (8) + 8-byte microseconds
    // since 2000-01-01 UTC in big-endian.
    //
    // Exact integer micros since the PostgreSQL epoch (no double rounding). A clock that counts microseconds goes back
    // further than an int64 of them counted from 2000, whose lowest value would be sent as `-infinity`.
    const int64_t unix_usecs = qb::unix_micros(value);
    if (unix_usecs < first_wall_usecs)
        throw_no_pg_timestamp(value);
    append_sized(buffer, unix_usecs - pg_epoch_usecs);
}

std::string
TypeConverter<qb::wall_time>::to_text(const qb::wall_time &value) {
    std::string text;
    append_text(text, value);
    return text;
}

void
TypeConverter<qb::wall_time>::append_text(std::string &out, const qb::wall_time &value) {
    // Floored seconds/fraction split (system_clock is signed): a pre-1970
    // sub-second instant must borrow a second, not truncate toward zero.
    const int64_t total_us  = qb::unix_micros(value);
    int64_t       whole_sec = total_us / 1000000;
    int64_t       microsecs = total_us % 1000000;
    if (microsecs < 0) {
        microsecs += 1000000;
        --whole_sec;
    }
    append_instant(out, whole_sec, microsecs, true);
}

// Flattened: the canonical entry carries the template's body. Left to itself, Apple clang 21 emitted the template once,
// out of line, and this entry as a lone tail call to it -- one more taken branch per decode, BM_DecodeTimestamptz
// +15 % against v3.2.1 on an M4 Pro.
#if defined(__GNUC__)
[[gnu::flatten]]
#endif
qb::wall_time
TypeConverter<qb::wall_time>::from_binary(std::span<const byte> buffer) {
    return wall_time_from_binary<qb::wall_time>(buffer);
}

qb::wall_time
TypeConverter<qb::wall_time>::from_text(const std::string &text) {
    // What the server writes: "YYYY-MM-DD HH:MM:SS[.ffffff][+HH[:MM[:SS]]][ BC]", the year with as many digits as it has past
    // 9999, and "infinity" or "-infinity".
    if (text == "infinity" || text == "-infinity")
        throw_no_wall_time(text);

    // Locale-free and overflow-safe. Each field is a signed integer prefix that skips leading whitespace, so the hour takes the
    // space before it; '-' and ':' are matched as they are. All six are required.
    const std::string_view sv   = text;
    std::size_t            pos  = 0;
    int                    hour = 0, min = 0, sec = 0;
    const auto             take = [&](int &out) noexcept {
        return qb::detail::scan_int_field(sv, pos, out);
    };
    const auto lit = [&](char c) noexcept {
        return qb::detail::scan_literal(sv, pos, c);
    };
    const auto days = scan_civil_day(sv, pos);
    if (!days || !take(hour) || !lit(':') || !take(min) || !lit(':') || !take(sec))
        throw_unreadable("timestamp", text);

    const auto usec = scan_fraction(sv, pos);
    if (!usec)
        throw error::client_error("invalid microsecond fraction in timestamp text: '" + text + "'");
    const auto of_day = micros_of_day(hour, min, sec, *usec);
    if (!of_day)
        throw_unreadable("timestamp", text);

    std::int64_t midnight = *days * 86400 - pg_epoch_usecs / 1000000; // of that zone's day, in seconds from PostgreSQL's epoch

    // Apply the trailing timestamptz offset if present (east-positive): the parsed
    // fields are local to that zone, so the UTC instant is (local - offset). Without
    // this, "12:00:00+02" decoded as "12:00:00Z". Without one the text is a timestamp's, which is read as UTC. A zone by
    // its name is not known here: read as UTC, it was another instant.
    std::string_view zone = sv.substr(pos);
    if (zone.ends_with(" BC"))
        zone.remove_suffix(3);
    if (zone.starts_with(' '))
        zone.remove_prefix(1);
    if (!zone.empty() && zone != "UTC" && zone != "GMT") {
        const auto offset = scan_zone(zone);
        if (!offset)
            return unpadded<qb::wall_time>("timestamp", text);
        midnight -= *offset;
    }

    // PostgreSQL's timestamps run from 4714-11-24 BC to 294276-12-31. In seconds first, a day wider for the clock: a year past them
    // can have more microseconds than an int64.
    constexpr std::int64_t first = -211813488000, end = 9223371331200;
    if (midnight < first - 86400 || midnight >= end)
        throw_no_wall_time(text);
    const std::int64_t pg_usecs = midnight * 1000000 + *of_day;
    if (pg_usecs < first * 1000000) // the last one is past every clock's
        throw_no_wall_time(text);
    return wall_time_from_pg(pg_usecs);
}

// ============================================================================
// TypeConverter<qb::json>
// ============================================================================

void
TypeConverter<qb::json>::to_binary(const qb::json &value, std::vector<byte> &buffer) {
    // For JSON format, we just store the JSON as a text representation
    std::string json_str = value.dump();

    // PostgreSQL JSON binary format is simply the JSON text
    buffer.reserve(4 + json_str.size());

    // 1. Write length of JSON string
    write_integer(buffer, checked_param_length(json_str.size()));

    // 2. Write JSON content as string
    buffer.insert(buffer.end(), json_str.begin(), json_str.end());
}

TypeConverter<qb::json>::value_type
TypeConverter<qb::json>::from_binary(std::span<const byte> buffer) {
    try {
        if (buffer.empty()) {
            throw std::runtime_error("Invalid JSON binary value: empty buffer");
        }

        // The protocol layer already stripped the per-field length prefix, and `json`
        // (unlike `jsonb`) has no version byte — so the buffer IS the JSON text value.
        // (The old `+ 4` dropped the first 4 chars; latent today because json columns
        // route to the text result format, but a real bug if ever binary-routed.)
        std::string json_str(reinterpret_cast<const char *>(buffer.data()), buffer.size());

        // PostgreSQL's binary JSON value is its text representation. An array
        // of pairs is an array, with no object marker to infer from its shape.
        return qb::json::parse(json_str);
    } catch (const std::exception &e) {
        throw std::runtime_error(std::string("Failed to parse JSON data: ") + e.what());
    }
}

TypeConverter<qb::json>::value_type
TypeConverter<qb::json>::from_text(const std::string &text) {
    try {
        return qb::json::parse(text);
    } catch (const std::exception &e) {
        throw std::runtime_error(std::string("Failed to parse JSON text: ") + e.what());
    }
}

// ============================================================================
// TypeConverter<qb::jsonb>
// ============================================================================

namespace {

#if QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
// Implementation details are isolated here, never in an installed header.
// One formatter per document; no shared state or cache of previously seen values.
class jsonb_float_formatter {
    using serializer_type = nlohmann::detail::serializer<nlohmann::json>;
    nlohmann::json::string_t       _rendered;
    std::optional<serializer_type> _serializer; // destroyed before its output string

public:
    jsonb_float_formatter()                                         = default;
    jsonb_float_formatter(const jsonb_float_formatter &)            = delete;
    jsonb_float_formatter &operator=(const jsonb_float_formatter &) = delete;

    const nlohmann::json::string_t &
    render(nlohmann::json::number_float_t number) {
        if (!_serializer)
            _serializer.emplace(nlohmann::detail::output_adapter<char, nlohmann::json::string_t>(_rendered), ' ',
                                nlohmann::json::error_handler_t::strict);
        _rendered.clear();
        _serializer->dump(nlohmann::json(number), false, false, 0);
        return _rendered;
    }
};
#endif

// Compare decimal VALUES, not JSON spellings: 1.2300, 1.23 and 123e-2 all
// normalize to the same coefficient and base-10 exponent. The SAX callback
// supplies the original lexeme even when an overflowing integer became double.
struct decimal_value {
    bool         negative = false;
    std::string  digits;
    std::int64_t exponent = 0;

    friend bool operator==(const decimal_value &, const decimal_value &) = default;
};

decimal_value
normalize_decimal(std::string_view text) {
    decimal_value value;
    std::size_t   i = 0;
    if (text[i] == '-') {
        value.negative = true;
        ++i;
    }

    bool         fraction        = false;
    std::int64_t fraction_digits = 0;
    value.digits.reserve(text.size());
    for (; i < text.size() && text[i] != 'e' && text[i] != 'E'; ++i) {
        if (text[i] == '.') {
            fraction = true;
        } else {
            value.digits.push_back(text[i]);
            if (fraction)
                ++fraction_digits;
        }
    }

    // PostgreSQL numeric's decimal exponent is bounded. A value supplied to
    // the direct converter with a larger exponent cannot be represented by
    // nlohmann double either; fail rather than overflow this comparison.
    std::int64_t explicit_exponent = 0;
    if (i < text.size()) {
        ++i;
        bool exponent_negative = false;
        if (text[i] == '+' || text[i] == '-') {
            exponent_negative = text[i] == '-';
            ++i;
        }
        for (; i < text.size(); ++i) {
            if (explicit_exponent > 1000000)
                throw error::client_error("JSONB numeric exponent exceeds comparison range");
            explicit_exponent = explicit_exponent * 10 + (text[i] - '0');
        }
        if (explicit_exponent > 1000000)
            throw error::client_error("JSONB numeric exponent exceeds comparison range");
        if (exponent_negative)
            explicit_exponent = -explicit_exponent;
    }

    const auto first = value.digits.find_first_not_of('0');
    if (first == std::string::npos)
        return {}; // positive and negative zero have the same numeric value
    value.digits.erase(0, first);
    const auto last = value.digits.find_last_not_of('0');
    value.exponent  = explicit_exponent - fraction_digits + static_cast<std::int64_t>(value.digits.size() - last - 1);
    value.digits.erase(last + 1);
    return value;
}

struct jsonb_precision_sax : nlohmann::json_sax<nlohmann::json> {
#if QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
    jsonb_float_formatter _formatter;
#endif

    bool
    null() override {
        return true;
    }
    bool
    boolean(bool) override {
        return true;
    }
    bool
    number_integer(number_integer_t) override {
        return true;
    }
    bool
    number_unsigned(number_unsigned_t) override {
        return true;
    }
    bool
    number_float(number_float_t number, const string_t &lexeme) override {
#if QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
        if (std::isfinite(number)) {
            const auto &rendered = _formatter.render(number);
            if (lexeme == rendered || normalize_decimal(lexeme) == normalize_decimal(rendered))
                return true;
        }
        throw error::client_error("JSONB numeric value cannot be represented without decimal rounding: " + lexeme);
#else
        if (!std::isfinite(number) || normalize_decimal(lexeme) != normalize_decimal(nlohmann::json(number).dump()))
            throw error::client_error("JSONB numeric value cannot be represented without decimal rounding: " + lexeme);
        return true;
#endif
    }
    bool
    string(string_t &) override {
        return true;
    }
    bool
    binary(binary_t &) override {
        return true;
    }
    bool
    start_object(std::size_t) override {
        return true;
    }
    bool
    key(string_t &) override {
        return true;
    }
    bool
    end_object() override {
        return true;
    }
    bool
    start_array(std::size_t) override {
        return true;
    }
    bool
    end_array() override {
        return true;
    }
    bool
    parse_error(std::size_t, const std::string &last_token, const nlohmann::json::exception &ex) override {
        // nlohmann reports a valid numeric lexeme outside double's range here,
        // before number_float() can inspect it. Keep syntax errors on the
        // malformed-JSON path; only its numeric-overflow code is value loss.
        if (ex.id == 406)
            throw error::client_error("JSONB numeric value exceeds the DOM floating range: " + last_token);
        return false;
    }
};

#if QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
#if NLOHMANN_JSON_VERSION_MINOR == 11
using jsonb_dom_sax_base = nlohmann::detail::json_sax_dom_parser<nlohmann::json>;
#else // The exact-version gate above leaves only 3.12.0 here.
using jsonb_input_adapter = decltype(nlohmann::detail::input_adapter(static_cast<const char *>(nullptr), static_cast<const char *>(nullptr)));
using jsonb_dom_sax_base  = nlohmann::detail::json_sax_dom_parser<nlohmann::json, jsonb_input_adapter>;
#endif

struct jsonb_precision_dom_sax : jsonb_dom_sax_base {
    jsonb_precision_sax _precision;

    explicit jsonb_precision_dom_sax(nlohmann::json &root)
        : jsonb_dom_sax_base(root, false) {}

    bool
    number_float(number_float_t number, const string_t &lexeme) {
        if (!_precision.number_float(number, lexeme))
            return false;
        return jsonb_dom_sax_base::number_float(number, lexeme);
    }

    bool
    parse_error(std::size_t position, const std::string &last_token, const nlohmann::json::exception &ex) {
        if (ex.id == 406)
            return _precision.parse_error(position, last_token, ex);
        return jsonb_dom_sax_base::parse_error(position, last_token, ex);
    }
};
#endif

qb::jsonb
parse_jsonb_checked(std::string_view text) {
#if QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
    nlohmann::json          root;
    jsonb_precision_dom_sax parser(root);
    const auto             *first = text.data();
    const auto             *last  = text.empty() ? first : first + text.size();
    if (!nlohmann::json::sax_parse(first, last, &parser))
        throw std::runtime_error("Invalid JSONB text");
    return qb::jsonb(std::move(root));
#else
    jsonb_precision_sax validator;
    if (!nlohmann::json::sax_parse(text.begin(), text.end(), &validator))
        throw std::runtime_error("Invalid JSONB text");
    return qb::jsonb(nlohmann::json::parse(text));
#endif
}

} // namespace

#undef QBM_PGSQL_JSONB_USE_AUDITED_INTERNALS
#undef QBM_PGSQL_JSONB_AUDITED_VERSION
#undef QBM_PGSQL_JSONB_CUSTOM_JSON_CONFIG

void
TypeConverter<qb::jsonb>::to_binary(const qb::jsonb &value, std::vector<byte> &buffer) {
    // ParamSerializer expects typbinary layout: Int32 byte length of payload,
    // then jsonb_recv payload: version 1 + UTF-8 JSON text (see jsonb_send/recv).
    std::string json_str = value.dump();
    buffer.reserve(sizeof(integer) + 1 + json_str.size());
    // +1 for the jsonb version byte; guard the full payload length against the int32 wire prefix.
    write_integer(buffer, checked_param_length(1 + json_str.size()));
    buffer.push_back(static_cast<byte>(1));
    buffer.insert(buffer.end(), json_str.begin(), json_str.end());
}

TypeConverter<qb::jsonb>::value_type
TypeConverter<qb::jsonb>::from_binary(std::span<const byte> buffer) {
    try {
        if (buffer.size() < 2) {
            throw std::runtime_error("Invalid JSONB binary format: buffer too small");
        }

        // Result values are typically jsonb_send's bytea payload (VARDATA): version
        // byte 1 then UTF-8 JSON. Some stacks may prefix a 4-byte varlena header.
        std::size_t json_off;
        if (static_cast<unsigned char>(buffer[0]) == 1U) {
            json_off = 1;
        } else if (buffer.size() >= 5 && static_cast<unsigned char>(buffer[4]) == 1U) {
            json_off = 5;
        } else {
            throw std::runtime_error("Unsupported JSONB binary format or version");
        }

        // jsonb_send carries canonical JSON text after the version byte. Its
        // structure is already unambiguous; preserve arrays of pairs as arrays.
        return parse_jsonb_checked(std::string_view(reinterpret_cast<const char *>(buffer.data() + json_off), buffer.size() - json_off));
    } catch (const error::client_error &) {
        throw;
    } catch (const std::exception &e) {
        throw std::runtime_error(std::string("Failed to parse JSONB data: ") + e.what());
    }
}

TypeConverter<qb::jsonb>::value_type
TypeConverter<qb::jsonb>::from_text(const std::string &text) {
    try {
        return parse_jsonb_checked(text);
    } catch (const error::client_error &) {
        throw;
    } catch (const std::exception &e) {
        throw std::runtime_error(std::string("Failed to parse JSONB text: ") + e.what());
    }
}

// ============================================================================
// TypeConverter<std::string>
// ============================================================================

void
TypeConverter<std::string>::to_binary(const value_type &value, std::vector<byte> &buffer) {
    // Bind framing for a text value: [int32 byte-length][raw bytes], no NUL terminator.
    integer len = checked_param_length(value.size());
    buffer.resize(buffer.size() + sizeof(integer));
    byte   *dest = &buffer[buffer.size() - sizeof(integer)];
    integer nbo  = qb::endian::to_big_endian(len);
    memcpy(dest, &nbo, sizeof(integer));

    // Write raw data (without null terminator)
    if (!value.empty()) {
        buffer.insert(buffer.end(), reinterpret_cast<const byte *>(value.data()), reinterpret_cast<const byte *>(value.data() + value.size()));
    }
}

TypeConverter<std::string>::value_type
TypeConverter<std::string>::from_binary(std::span<const byte> buffer) {
    // The protocol layer has already stripped the per-field length prefix, so the buffer IS
    // the value bytes (a text/varchar value, or a bytea read as a string). Read them VERBATIM,
    // preserving any embedded/leading NULs.
    //
    // (The old code reinterpreted the first 4 bytes as an int32 length prefix and stripped them
    //  -> for real value bytes that prefix-as-length was garbage, so e.g. a 6-byte bytea
    //  {00 00 01 02 'h' 'i'} decoded its first 4 bytes to len=258 > remaining 2 and returned ""
    //  -- as<std::string>() on any binary value silently produced an empty/wrong string.)
    return std::string(reinterpret_cast<const char *>(buffer.data()), buffer.size());
}

// ============================================================================
// The type of a binary column against the C++ type it is read as
// ============================================================================

QB_NOINLINE QB_COLD void
refuse_binary_column(std::string_view const what, oid const column, std::span<const oid> const accepted, bool const element) {
    // text and json come in binary as the elements of their arrays alone.
    if (!type_oid_prefers_binary_result_format(column) && !(element && (column == oid::text || column == oid::json)))
        return;
    std::ostringstream out;
    out << what << " is of type " << column << "; the C++ type asked for is read from ";
    for (std::size_t i = 0; i < accepted.size(); ++i)
        out << (i == 0 ? "" : i + 1 == accepted.size() ? " or " : ", ") << accepted[i];
    out << ": cast it in the query, or read it as the type it has";
    throw error::field_type_mismatch(out.str());
}

// ============================================================================
// NUMERIC limb codec (free functions)
// ============================================================================

namespace {

[[noreturn]] void
throw_malformed_numeric() {
    throw error::client_error("malformed NUMERIC binary value: it is shorter than its header says");
}

} // namespace

std::string
decode_pg_numeric(const byte *data, std::size_t size) {
    std::string out;
    append_pg_numeric_text(out, data, size);
    return out;
}

void
append_pg_numeric_text(std::string &out, const byte *data, std::size_t size) {
    auto rd16 = [](const byte *p) -> std::uint16_t {
        std::uint16_t be;
        std::memcpy(&be, p, sizeof(be));
        return qb::endian::from_big_endian(be);
    };
    if (size < 8)
        throw_malformed_numeric();
    const std::uint16_t ndigits = rd16(data + 0);
    const std::int16_t  weight  = static_cast<std::int16_t>(rd16(data + 2));
    const std::uint16_t sign    = rd16(data + 4);
    const std::uint16_t dscale  = rd16(data + 6);

    if (sign == 0xC000) {
        out += "NaN";
        return;
    }
    if (sign == 0xD000) {
        out += "Infinity";
        return;
    }
    if (sign == 0xF000) {
        out += "-Infinity";
        return;
    }
    if (size < static_cast<std::size_t>(8) + static_cast<std::size_t>(ndigits) * 2)
        throw_malformed_numeric();

    // Written in place, into room for the longest text, then trimmed. rd16 yields the full uint16
    // domain, including historical non-canonical limbs above 9999: a limb is at most five digits,
    // padding is a minimum width, and the fraction overshoots dscale by at most four before its cut.
    const std::size_t integer_digits = weight < 0 ? 1 : (static_cast<std::size_t>(weight) + 1) * 5;
    const std::size_t at             = out.size();
    out.resize(at + 1 + integer_digits + 1 + static_cast<std::size_t>(dscale) + 4);
    char      *p        = out.data() + at;
    const auto put_limb = [](char *w, std::uint16_t limb, bool pad_four) -> char * { // returns the end of what it wrote
        if (pad_four && limb < 10000) {
            w[0] = static_cast<char>('0' + limb / 1000);
            w[1] = static_cast<char>('0' + limb / 100 % 10);
            w[2] = static_cast<char>('0' + limb / 10 % 10);
            w[3] = static_cast<char>('0' + limb % 10);
            return w + 4;
        } else {
            return std::to_chars(w, w + 5, limb).ptr; // the leading limb, unpadded, or a five-digit one
        }
    };
    if (sign == 0x4000)
        *p++ = '-';

    // Integer part: base-10000 limbs at positions weight..0 (digit indices 0..weight).
    if (weight < 0) {
        *p++ = '0';
    } else {
        for (int i = 0; i <= weight; ++i)
            p = put_limb(p, (i < ndigits) ? rd16(data + 8 + i * 2) : 0, i != 0);
    }

    // Fraction part: exactly dscale digits, limbs from index weight+1 onward.
    if (dscale > 0) {
        *p++                 = '.';
        char *const fraction = p;
        for (int idx = weight + 1; p - fraction < dscale; ++idx)
            p = put_limb(p, (idx >= 0 && idx < ndigits) ? rd16(data + 8 + idx * 2) : 0, true);
        p = fraction + dscale;
    }
    out.resize(static_cast<std::size_t>(p - out.data()));
}

std::vector<byte>
encode_pg_numeric(const std::string &in) {
    // One output buffer, written in place (Huly QB-1088): the limbs are read straight from the digits
    // of `in`, with no intermediate string, vector or concatenation, so the cost of this function does
    // not hang on whether the compiler inlines the string helpers the rest of the TU also calls.
    const auto put16 = [](byte *p, std::uint16_t v) {
        p[0] = static_cast<byte>(v >> 8);
        p[1] = static_cast<byte>(v & 0xff);
    };
    const auto special = [&put16](std::uint16_t sign) {
        std::vector<byte> out(8, byte{0});
        put16(out.data() + 4, sign);
        return out;
    };

    // Non-finite values.
    if (in == "NaN")
        return special(0xC000);
    if (in == "Infinity" || in == "+Infinity")
        return special(0xD000);
    if (in == "-Infinity")
        return special(0xF000);

    std::size_t i   = 0;
    bool        neg = false;
    if (i < in.size() && (in[i] == '+' || in[i] == '-')) {
        neg = (in[i] == '-');
        ++i;
    }
    // Strict: every character of the integer/fraction part must be a digit (or the single
    // decimal point). Previously any non-digit was SILENTLY skipped, so "abc" encoded as the
    // zero NUMERIC, "12abc" as 12, and "1e5" as 15 — silent data corruption sent to the server.
    // A malformed value must fail loudly, like every other from_text/encode path.
    const auto reject = [&in]() {
        throw error::client_error("invalid NUMERIC text representation: '" + in + "'");
    };
    const std::size_t int_begin = i;
    for (; i < in.size() && in[i] != '.'; ++i) {
        if (in[i] < '0' || in[i] > '9')
            reject();
    }
    const std::size_t int_digits = i - int_begin;
    std::size_t       frac_begin = i;
    if (i < in.size() && in[i] == '.') {
        frac_begin = ++i;
        for (; i < in.size(); ++i) {
            if (in[i] < '0' || in[i] > '9')
                reject();
        }
    }
    const std::size_t frac_digits = i - frac_begin;
    // No digits at all ("", "+", "-", ".", "+.") is not a number.
    if (int_digits == 0 && frac_digits == 0)
        reject();
    const int dscale = static_cast<int>(frac_digits);

    // Base-10000 limbs on limb boundaries: the integer digits left-padded, the fraction digits
    // right-padded, each to a multiple of 4 decimal digits; a padding position reads as 0.
    const std::size_t int_pad = (4 - int_digits % 4) % 4;
    const std::size_t n_int   = (int_digits + int_pad) / 4;
    const std::size_t n_frac  = (frac_digits + 3) / 4;
    std::vector<byte> out(8 + 2 * (n_int + n_frac));
    byte *const       limbs = out.data() + 8;
    for (std::size_t k = 0; k < n_int; ++k) {
        int v = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const std::size_t at = k * 4 + j; // in the padded integer digits
            v                    = v * 10 + (at < int_pad ? 0 : in[int_begin + at - int_pad] - '0');
        }
        put16(limbs + 2 * k, static_cast<std::uint16_t>(v));
    }
    for (std::size_t k = 0; k < n_frac; ++k) {
        int v = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const std::size_t at = k * 4 + j; // in the padded fraction digits
            v                    = v * 10 + (at < frac_digits ? in[frac_begin + at] - '0' : 0);
        }
        put16(limbs + 2 * (n_int + k), static_cast<std::uint16_t>(v));
    }

    // Strip leading zero limbs (each lowers the weight) and trailing zero limbs
    // (dscale is preserved regardless).
    const auto zero = [limbs](std::size_t k) {
        return limbs[2 * k] == 0 && limbs[2 * k + 1] == 0;
    };
    int         weight = static_cast<int>(n_int) - 1;
    std::size_t start  = 0;
    std::size_t end    = n_int + n_frac;
    while (start < end && zero(start)) {
        ++start;
        --weight;
    }
    while (end > start && zero(end - 1))
        --end;

    const std::size_t ndigits = end - start;
    std::uint16_t     sign    = neg ? 0x4000 : 0x0000;
    if (ndigits == 0) { // exact zero: normalize weight/sign, keep dscale
        weight = 0;
        sign   = 0x0000;
    }
    if (start > 0)
        std::memmove(limbs, limbs + 2 * start, 2 * ndigits);
    out.resize(8 + 2 * ndigits);
    put16(out.data() + 0, static_cast<std::uint16_t>(ndigits));
    put16(out.data() + 2, static_cast<std::uint16_t>(static_cast<std::int16_t>(weight)));
    put16(out.data() + 4, sign);
    put16(out.data() + 6, static_cast<std::uint16_t>(dscale));
    return out;
}

// ============================================================================
// TypeConverter<numeric>
// ============================================================================

void
TypeConverter<numeric>::to_binary(const value_type &num, std::vector<byte> &buffer) {
    // Real PostgreSQL binary NUMERIC, framed with the 4-byte length prefix the
    // Bind/param wire expects (parameters are sent in binary format, see
    // ExecuteQuery). The previous implementation sent the decimal text bytes,
    // which PostgreSQL then mis-parsed as binary.
    const std::vector<byte> body = encode_pg_numeric(num.str());
    const integer           len  = checked_param_length(body.size());
    buffer.resize(buffer.size() + sizeof(integer));
    byte   *dest = &buffer[buffer.size() - sizeof(integer)];
    integer nbo  = qb::endian::to_big_endian(len);
    std::memcpy(dest, &nbo, sizeof(integer));
    buffer.insert(buffer.end(), body.begin(), body.end());
}

TypeConverter<numeric>::value_type
TypeConverter<numeric>::from_binary(std::span<const byte> buffer) {
    value_type result;
    append_text_from_binary(result.value, buffer);
    return result;
}

void
TypeConverter<numeric>::append_text_from_binary(std::string &out, std::span<const byte> buffer) {
    // The result path hands us the value bytes only — the per-field length
    // prefix is stripped by the protocol layer. The to_binary round-trip path
    // instead includes the 4-byte length prefix; detect it (prefix value equals
    // the remaining byte count, impossible for a real value-first buffer) and
    // skip it before decoding.
    if (buffer.size() >= sizeof(integer) + 8) {
        integer len = 0;
        std::memcpy(&len, buffer.data(), sizeof(integer));
        len = qb::endian::from_big_endian(len);
        if (len >= 0 && static_cast<size_t>(len) == buffer.size() - sizeof(integer)) {
            append_pg_numeric_text(out, buffer.data() + sizeof(integer), buffer.size() - sizeof(integer));
            return;
        }
    }
    append_pg_numeric_text(out, buffer.data(), buffer.size());
}

// ============================================================================
// TypeConverter<qb::date>
// ============================================================================

namespace {

[[noreturn]] QB_NOINLINE void
throw_no_pg_date(const qb::date &day) {
    throw error::client_error("qb::date " + TypeConverter<qb::date>::to_text(day)
                              + " is before the first date PostgreSQL holds, 4714-11-24 BC: bind the text '-infinity' for no beginning");
}

} // namespace

void
TypeConverter<qb::date>::to_binary(const value_type &d, std::vector<byte> &buffer) {
    // Counted from 2000, the first days of qb::date have no int32, whose lowest value would be sent as `-infinity`.
    const std::int64_t pg_days = d.days_since_epoch() - DAYS_1970_TO_2000;
    if (pg_days <= PG_MINUS_INFINITY)
        throw_no_pg_date(d);
    append_sized(buffer, static_cast<std::int32_t>(pg_days));
}

std::string
TypeConverter<qb::date>::to_text(const value_type &d) {
    std::string text;
    append_civil_day(text, d.days_since_epoch());
    return text;
}

namespace {

/// The days of a binary DATE value, whatever they stand for.
inline std::int32_t
pg_days_from_binary(std::span<const byte> buffer) {
    std::int32_t net_days = 0;
    std::memcpy(&net_days, fixed_width_value(buffer, sizeof(net_days), "date").data(), sizeof(net_days));
    return qb::endian::from_big_endian(net_days);
}

[[noreturn]] QB_NOINLINE void
throw_no_date(const std::string &value) {
    throw error::client_error("PostgreSQL date '" + value
                              + "' is no day a qb::date holds: select the column as text (column::text) and read a std::string");
}

/// Append the text of @p pg_days, the value of a binary DATE.
void
append_pg_days(std::string &out, std::int32_t pg_days) {
    using days = TypeConverter<qb::date>;
    if (pg_days == days::PG_INFINITY)
        out += "infinity";
    else if (pg_days == days::PG_MINUS_INFINITY)
        out += "-infinity";
    else
        append_civil_day(out, static_cast<std::int64_t>(pg_days) + days::DAYS_1970_TO_2000);
}

/// The same for a binary value.
[[noreturn]] QB_NOINLINE void
throw_no_date(std::int32_t pg_days) {
    std::string value;
    append_pg_days(value, pg_days);
    throw_no_date(value);
}

/// The day of a binary value far from today, where the infinities are.
QB_NOINLINE qb::date
far_date(std::int32_t pg_days) {
    using days = TypeConverter<qb::date>;
    // The last day PostgreSQL holds, 5874897-12-31, is one of qb::date's. What is past them is `infinity`, or no date at all.
    if (pg_days == days::PG_MINUS_INFINITY || pg_days > days::PG_INFINITY - days::DAYS_1970_TO_2000)
        throw_no_date(pg_days);
    return qb::date::from_days_since_epoch(pg_days + days::DAYS_1970_TO_2000);
}

QB_NOINLINE qb::date
prefixed_date(std::span<const byte> buffer) {
    return TypeConverter<qb::date>::from_binary(prefixed_value(buffer, sizeof(std::int32_t), "date"));
}

} // namespace

TypeConverter<qb::date>::value_type
TypeConverter<qb::date>::from_binary(std::span<const byte> buffer) {
    // A column's every row is read here: what is rare is called last, out of line, and the function needs no frame.
    if (buffer.size() != sizeof(std::int32_t))
        return prefixed_date(buffer);
    const std::int32_t     pg_days  = pg_days_from_binary(buffer);
    constexpr std::int32_t ordinary = std::int32_t{1} << 30; // 2.9 million years
    if (pg_days < -ordinary || pg_days >= ordinary)
        return far_date(pg_days);
    return qb::date::from_days_since_epoch(pg_days + DAYS_1970_TO_2000);
}

TypeConverter<qb::date>::value_type
TypeConverter<qb::date>::from_text(const std::string &text) {
    if (text == "infinity" || text == "-infinity")
        throw_no_date(text);
    std::size_t pos  = 0;
    const auto  days = scan_civil_day(text, pos);
    // What follows the day, if anything does, is the time of a timestamp, or " BC".
    if (!days || (pos < text.size() && text[pos] != ' ' && text[pos] != 'T'))
        throw_unreadable("date", text);
    const qb::date day = qb::date::from_days_since_epoch(*days);
    if (day.days_since_epoch() != *days)
        throw_no_date(text);
    return day;
}

void
append_pg_date(std::string &out, std::span<const byte> buffer) {
    append_pg_days(out, pg_days_from_binary(buffer));
}

// ============================================================================
// TypeConverter<qb::time_of_day>
// ============================================================================

void
TypeConverter<qb::time_of_day>::to_binary(const value_type &t, std::vector<byte> &buffer) {
    buffer.resize(buffer.size() + sizeof(integer));
    byte   *dest = &buffer[buffer.size() - sizeof(integer)];
    integer nbo  = qb::endian::to_big_endian(8);
    std::memcpy(dest, &nbo, sizeof(integer));
    int64_t     net_micros = qb::endian::to_big_endian(static_cast<int64_t>(t.since_midnight().count()));
    const byte *bytes      = reinterpret_cast<const byte *>(&net_micros);
    buffer.insert(buffer.end(), bytes, bytes + sizeof(int64_t));
}

TypeConverter<qb::time_of_day>::value_type
TypeConverter<qb::time_of_day>::from_binary(std::span<const byte> buffer) {
    int64_t net_micros = 0;
    std::memcpy(&net_micros, fixed_width_value(buffer, sizeof(net_micros), "time").data(), sizeof(net_micros));
    return qb::time_of_day::from_micros(qb::endian::from_big_endian(net_micros));
}

TypeConverter<qb::time_of_day>::value_type
TypeConverter<qb::time_of_day>::from_text(const std::string &text) {
    const auto time = scan_clock(text);
    if (!time)
        return unpadded<qb::time_of_day>("time", text);
    return *time;
}

// ============================================================================
// TypeConverter<qb::time_of_day_tz>
// ============================================================================

void
TypeConverter<qb::time_of_day_tz>::to_binary(const value_type &z, std::vector<byte> &buffer) {
    // east+ -> west+ wire, an int32: an offset it does not hold has no other to be sent as.
    if (!std::in_range<std::int32_t>(z.offset.count()) || !std::in_range<std::int32_t>(-z.offset.count()))
        throw error::client_error("a UTC offset of " + std::to_string(z.offset.count()) + " seconds is outside what a PostgreSQL timetz holds");
    buffer.resize(buffer.size() + sizeof(integer));
    byte   *dest = &buffer[buffer.size() - sizeof(integer)];
    integer nbo  = qb::endian::to_big_endian(12);
    std::memcpy(dest, &nbo, sizeof(integer));
    int64_t     net_micros = qb::endian::to_big_endian(static_cast<int64_t>(z.tod.since_midnight().count()));
    const byte *b1         = reinterpret_cast<const byte *>(&net_micros);
    buffer.insert(buffer.end(), b1, b1 + sizeof(int64_t));
    int32_t     net_offset = qb::endian::to_big_endian(static_cast<int32_t>(-z.offset.count()));
    const byte *b2         = reinterpret_cast<const byte *>(&net_offset);
    buffer.insert(buffer.end(), b2, b2 + sizeof(int32_t));
}

TypeConverter<qb::time_of_day_tz>::value_type
TypeConverter<qb::time_of_day_tz>::from_binary(std::span<const byte> buffer) {
    int64_t    net_micros = 0;
    int32_t    net_offset = 0;
    const auto value      = fixed_width_value(buffer, sizeof(net_micros) + sizeof(net_offset), "timetz");
    std::memcpy(&net_micros, value.data(), sizeof(net_micros));
    std::memcpy(&net_offset, value.data() + sizeof(net_micros), sizeof(net_offset));
    return qb::time_of_day_tz{
        qb::time_of_day::from_micros(qb::endian::from_big_endian(net_micros)),
        std::chrono::seconds{-static_cast<std::int64_t>(qb::endian::from_big_endian(net_offset))}
    };
}

TypeConverter<qb::time_of_day_tz>::value_type
TypeConverter<qb::time_of_day_tz>::from_text(const std::string &text) {
    // PostgreSQL TIMETZ text: "HH:MM:SS[.ffffff]±HH[:MM[:SS]]" (e.g.
    // "14:30:45.123456+02:00", "08:00:00-05"). Split the time from the
    // trailing offset (the first +/- or Z after position 0), parse each. A time
    // without one is a TIME's, and its offset is not known to be zero.
    const std::size_t zone_pos = text.find_first_of("+-Zz", 1);
    if (zone_pos == std::string::npos)
        throw_unreadable("timetz", text);
    const auto time   = scan_clock(std::string_view{text}.substr(0, zone_pos));
    const auto offset = scan_zone(std::string_view{text}.substr(zone_pos));
    if (!time || !offset)
        return unpadded<qb::time_of_day_tz>("timetz", text);
    return qb::time_of_day_tz{*time, std::chrono::seconds{*offset}};
}

void
append_pg_time(std::string &out, std::span<const byte> buffer, bool with_zone) {
    const auto value = with_zone ? TypeConverter<qb::time_of_day_tz>::from_binary(buffer)
                                 : qb::time_of_day_tz{TypeConverter<qb::time_of_day>::from_binary(buffer), {}};
    const auto us    = value.tod.since_midnight().count();
    if (us < 0 || us > 86400000000LL)
        throw error::client_error("results::json(): time outside 00:00:00 to 24:00:00");
    char  text[24]; // HH:MM:SS.ffffff+HH:MM:SS
    auto *end = put_clock(text, static_cast<unsigned>(us / 1000000), static_cast<unsigned>(us % 1000000), true);
    if (with_zone) {
        const auto east   = value.offset.count();
        const auto offset = static_cast<unsigned>(east < 0 ? -east : east);
        if (offset >= 16 * 3600)
            throw error::client_error("results::json(): timetz offset outside -15:59:59 to +15:59:59");
        *end++ = east < 0 ? '-' : '+';
        end    = qb::detail::put_two(end, offset / 3600);
        if (offset % 3600) {
            *end++ = ':';
            end    = qb::detail::put_two(end, offset / 60 % 60);
        }
        if (offset % 60) {
            *end++ = ':';
            end    = qb::detail::put_two(end, offset % 60);
        }
    }
    out.append(text, end);
}

// ============================================================================
// TypeConverter<qb::calendar_interval>
// ============================================================================

void
TypeConverter<qb::calendar_interval>::to_binary(const value_type &iv, std::vector<byte> &buffer) {
    buffer.resize(buffer.size() + sizeof(integer));
    byte   *dest = &buffer[buffer.size() - sizeof(integer)];
    integer nbo  = qb::endian::to_big_endian(16);
    std::memcpy(dest, &nbo, sizeof(integer));
    int64_t     net_micros = qb::endian::to_big_endian(static_cast<int64_t>(iv.micros.count()));
    const byte *b          = reinterpret_cast<const byte *>(&net_micros);
    buffer.insert(buffer.end(), b, b + sizeof(int64_t));
    int32_t net_days = qb::endian::to_big_endian(iv.days);
    b                = reinterpret_cast<const byte *>(&net_days);
    buffer.insert(buffer.end(), b, b + sizeof(int32_t));
    int32_t net_months = qb::endian::to_big_endian(iv.months);
    b                  = reinterpret_cast<const byte *>(&net_months);
    buffer.insert(buffer.end(), b, b + sizeof(int32_t));
}

TypeConverter<qb::calendar_interval>::value_type
TypeConverter<qb::calendar_interval>::from_binary(std::span<const byte> buffer) {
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
    const byte *p = fixed_width_value(buffer, 16, "interval").data();
    return qb::calendar_interval{rd32(p + 12), rd32(p + 8), std::chrono::microseconds{rd64(p + 0)}};
}

std::string
TypeConverter<qb::calendar_interval>::to_text(const value_type &iv) {
    using fields = std::numeric_limits<std::int32_t>;
    if (iv == value_type{fields::max(), fields::max(), std::chrono::microseconds::max()})
        return "infinity";
    if (iv == value_type{fields::min(), fields::min(), std::chrono::microseconds::min()})
        return "-infinity";
    return iv.to_string();
}

void
append_pg_interval(std::string &out, std::span<const byte> buffer, bool array_element) {
    const auto iv = TypeConverter<qb::calendar_interval>::from_binary(buffer);
    if (iv == qb::calendar_interval{INT32_MAX, INT32_MAX, std::chrono::microseconds::max()}) {
        out += "infinity";
        return;
    }
    if (iv == qb::calendar_interval{INT32_MIN, INT32_MIN, std::chrono::microseconds::min()}) {
        out += "-infinity";
        return;
    }

    // At most 16 bytes for years, 9 for months, 17 for days, 25 for the clock and two quotes.
    char       text[80];
    char      *p        = text;
    const bool calendar = iv.months || iv.days;
    const bool quote    = array_element && calendar;
    if (quote)
        *p++ = '"';
    bool       first    = true;
    bool       negative = false;
    const auto field    = [&](std::int32_t n, std::string_view unit) {
        if (!n)
            return;
        if (!first)
            *p++ = ' ';
        if (negative && n > 0)
            *p++ = '+';
        p = std::to_chars(p, p + 11, n).ptr;
        p = std::copy(unit.begin(), unit.end(), p);
        if (n != 1)
            *p++ = 's';
        first    = false;
        negative = n < 0;
    };
    field(iv.months / 12, " year");
    field(iv.months % 12, " mon");
    field(iv.days, " day");
    const auto us = iv.micros.count();
    if (us || !calendar) {
        if (calendar)
            *p++ = ' ';
        if (us < 0)
            *p++ = '-';
        else if (negative)
            *p++ = '+';
        // Split before negation so the smallest int64 has a representable magnitude.
        p = put_clock(p, static_cast<std::uint64_t>(std::abs(us / 1000000)), static_cast<unsigned>(std::abs(us % 1000000)), true);
    }
    if (quote)
        *p++ = '"';
    out.append(text, p);
}

namespace {

[[noreturn]] void
unsupported_interval_style(const char *style) {
    throw error::client_error(std::string("PostgreSQL interval in ") + style
                              + " style: SET IntervalStyle = postgres or use a prepared statement");
}

// An interval clock may run past midnight. Take the sign from the text even for -00 hours.
// Add or subtract the remainder directly so INT64_MIN never needs to be negated.
std::optional<std::int64_t>
interval_clock(std::int64_t hours, bool negative, std::string_view tail) {
    constexpr std::int64_t per_hour = 3600000000;
    constexpr auto         max_hour = INT64_MAX / per_hour;
    if (hours < -max_hour || hours > max_hour || tail.size() < 6 || tail[3] != ':')
        return std::nullopt;
    const auto minutes = two_digits(tail.data() + 1);
    const auto seconds = two_digits(tail.data() + 4);
    if (minutes > 59 || seconds > 59 || (tail.size() != 6 && (tail.size() < 8 || tail.size() > 13 || tail[6] != '.')))
        return std::nullopt;
    std::size_t pos      = 6;
    const auto  fraction = scan_fraction(tail, pos);
    if (!fraction || pos != tail.size())
        return std::nullopt;
    const auto whole = hours * per_hour;
    const auto part  = (minutes * 60LL + seconds) * 1000000 + *fraction;
    if (negative ? whole < INT64_MIN + part : whole > INT64_MAX - part)
        return std::nullopt;
    return negative ? whole - part : whole + part;
}

} // namespace

qb::calendar_interval
parse_pg_interval(const std::string &text) {
    using micros = std::chrono::microseconds;
    if (text == "infinity")
        return {INT32_MAX, INT32_MAX, micros::max()};
    if (text == "-infinity")
        return {INT32_MIN, INT32_MIN, micros::min()};
    std::string_view rest = text;
    if (rest.starts_with('@')) {
        if (text == "@ 0")
            return {};
        unsupported_interval_style("postgres_verbose");
    }
    if (rest.starts_with('P')) {
        if (text == "PT0S")
            return {};
        unsupported_interval_style("iso_8601");
    }

    // Each unit occurs at most once, in descending order. PostgreSQL signs the
    // fields independently and can write an explicit plus after a negative field.
    enum Unit { none, year, month, day };
    Unit                  previous = none;
    qb::calendar_interval result;
    while (!rest.empty()) {
        rest                 = qb::detail::ltrim_ascii_ws(rest);
        const bool  negative = rest.starts_with('-');
        std::size_t used     = 0;
        const auto  number   = qb::to_number_prefix<std::int64_t>(rest, &used);
        if (!number)
            break;
        rest.remove_prefix(used);
        if (rest.starts_with(':')) {
            const auto time = interval_clock(*number, negative, rest);
            if (!time)
                break;
            result.micros = micros{*time};
            return result;
        }
        if (previous == none && (rest.starts_with('-') || (rest.size() > 1 && rest[0] == ' ' && rest[1] >= '0' && rest[1] <= '9')))
            unsupported_interval_style("sql_standard");
        if (!rest.starts_with(' ') || !std::in_range<std::int32_t>(*number))
            break;
        rest.remove_prefix(1);
        const auto word = rest.substr(0, rest.find(' '));
        if (previous < year && (word == "year" || word == "years") && std::in_range<std::int32_t>(*number * 12)) {
            result.months = static_cast<std::int32_t>(*number * 12);
            previous      = year;
        } else if (previous < month && (word == "mon" || word == "mons") && std::in_range<std::int32_t>(result.months + *number)) {
            result.months = static_cast<std::int32_t>(result.months + *number);
            previous      = month;
        } else if (previous < day && (word == "day" || word == "days")) {
            result.days = static_cast<std::int32_t>(*number);
            previous    = day;
        } else {
            break;
        }
        if (word.size() == rest.size())
            return result;
        rest.remove_prefix(word.size() + 1);
    }
    // Whatever the text begins with: an older server's sql_standard writes its smallest count of days "--2147483648 0:00:00",
    // which no first field announces. The way out of another style is the same for every text that is not read.
    throw error::client_error("Cannot parse interval from text: '" + text
                              + "': the default IntervalStyle is read; SET IntervalStyle = postgres or use a prepared statement");
}

TypeConverter<qb::calendar_interval>::value_type
TypeConverter<qb::calendar_interval>::from_text(const std::string &text) {
    if (const auto seconds = interval_seconds(text))
        return {0, 0, checked_duration_cast<std::chrono::microseconds>(std::chrono::seconds(*seconds), [&] {
                    return "PostgreSQL interval '" + text + "' exceeds the range of microseconds";
                })};
    return parse_pg_interval(text);
}

// ============================================================================
// TypeConverter<std::vector<std::byte>>
// ============================================================================

void
TypeConverter<std::vector<std::byte>>::to_binary(const value_type &v, std::vector<byte> &buffer) {
    const integer len = checked_param_length(v.size());
    buffer.resize(buffer.size() + sizeof(integer));
    byte   *dest = &buffer[buffer.size() - sizeof(integer)];
    integer nbo  = qb::endian::to_big_endian(len);
    std::memcpy(dest, &nbo, sizeof(integer));
    for (std::byte b : v)
        buffer.push_back(static_cast<byte>(b));
}

TypeConverter<std::vector<std::byte>>::value_type
TypeConverter<std::vector<std::byte>>::from_binary(std::span<const byte> buffer) {
    value_type out;
    out.reserve(buffer.size());
    for (byte b : buffer)
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(b)));
    return out;
}

TypeConverter<std::vector<std::byte>>::value_type
TypeConverter<std::vector<std::byte>>::from_text(const std::string &text) {
    // PostgreSQL bytea hex output: "\xDEADBEEF". Strip the "\x" marker and decode
    // with qb::crypto::hex_to_string (the same codec pgsql uses for MD5 auth; it
    // rejects odd-length / non-hex input by returning "", which is no empty bytea).
    std::string_view hex{text};
    if (hex.size() >= 2 && hex[0] == '\\' && hex[1] == 'x')
        hex.remove_prefix(2);
    const std::string decoded = qb::crypto::hex_to_string(std::string{hex});
    if (decoded.size() * 2 != hex.size())
        throw error::client_error("invalid bytea hex text: '" + text + "'");
    value_type out;
    out.reserve(decoded.size());
    for (char c : decoded)
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
    return out;
}

std::string
TypeConverter<std::vector<std::byte>>::to_text(const value_type &v) {
    // Emit PostgreSQL hex format "\x..." via qb::crypto::to_hex_string (lowercase).
    std::string raw;
    raw.reserve(v.size());
    for (std::byte b : v)
        raw.push_back(static_cast<char>(b));
    return "\\x" + qb::crypto::to_hex_string(raw, qb::crypto::range_hex_lower);
}

} // namespace qb::pg::detail
