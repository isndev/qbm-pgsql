/**
 * @file datastructures.cpp
 * @brief Unit tests for the daemon-free pgsql data structures that the legacy
 *        "data-types" monolith mis-filed: resultset move/dtor semantics,
 *        row_data::null_map (vector<bool> bitmap), the ParamSerializer batch buffer,
 *        connection_options keepalive defaults, and the Reply<T>/Reply<void> monadic
 *        combinators. None of these are TypeConverter codecs.
 *
 * Pure logic, no daemon, no event loop. Split out of the legacy monolith
 * `test-data-types.cpp`.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

// The first include: the header stands alone, as every header of the module does. It did not compile, in 3.3.0 too, and no
// header of the module includes it (Huly QB-1283).
#include <qbm/pgsql/field_handler.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <initializer_list>
#include <istream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>
#include "../../shared/interval_texts.h"
#include "../../shared/pg_wire_ground_truth.hpp"
#include <qbm/pgsql/pgsql.h>
#include <qbm/pgsql/util/streambuf.h>

using namespace qb::pg;
using namespace qb::pg::detail;

// ----------------------------------------------------------------------------
// Populated-resultset fixture (daemon-free): hand-build a detail::result_impl
// with text-format columns, then wrap it in a *borrowing* resultset
// (resultset(result_impl_ptr)) so every row/field/iterator access path in
// src/resultset.cpp runs without a live connection. The protocol layer strips
// the per-field length prefix, so each field's bytes ARE the text value.
// ----------------------------------------------------------------------------
namespace {

// Build a result_impl owning `ncols` text columns named col0..colN and the
// supplied rows. A field whose string is the sentinel "\0NULL" is encoded as
// SQL NULL via the null_map; otherwise its raw bytes are the value.
struct PopulatedResult {
    detail::result_impl impl;

    explicit PopulatedResult(std::vector<std::string> names, std::vector<std::vector<std::string>> rows, std::vector<bool> nulls_flat = {}) {
        auto &desc = impl.row_description();
        for (std::size_t i = 0; i < names.size(); ++i) {
            field_description fd{};
            fd.name             = names[i];
            fd.table_oid        = 0;
            fd.attribute_number = static_cast<smallint>(i);
            fd.type_oid         = static_cast<oid>(25); // TEXT
            fd.type_size        = -1;
            fd.type_mod         = -1;
            fd.format_code      = protocol_data_format::Text;
            desc.push_back(fd);
        }
        std::size_t flat = 0;
        for (auto const &cells : rows) {
            row_data rd;
            integer  off = 0;
            for (std::size_t c = 0; c < cells.size(); ++c) {
                rd.offsets.push_back(off);
                bool is_null = !nulls_flat.empty() && flat < nulls_flat.size() && nulls_flat[flat];
                rd.null_map.push_back(is_null);
                if (!is_null) {
                    for (char ch : cells[c])
                        rd.data.push_back(static_cast<byte>(ch));
                    off += static_cast<integer>(cells[c].size());
                }
                ++flat;
            }
            impl.rows().push_back(std::move(rd));
        }
    }

    // Borrowing wrapper — the resultset observes impl without owning it.
    resultset
    rs() {
        return resultset(&impl);
    }
};

} // namespace

// A `long` and a `long long` read a column, whichever of the two the platform's `int64_t` is.
TEST(ResultsetPopulated, ALongAndALongLongReadAColumn) {
    PopulatedResult pr({"n"}, {{"42"}});
    resultset       rs = pr.rs();

    EXPECT_EQ(rs[0][0].as<long>(), 42);
    EXPECT_EQ(rs[0][0].as<std::optional<long long>>(), 42);

    pr.impl.rows()[0].data = {0, 0, 0, 42}; // int4, as a prepared statement returns it to a 4-octet `long`
    if constexpr (sizeof(long) == 8)
        pr.impl.rows()[0].data.insert(pr.impl.rows()[0].data.begin(), 4, 0);
    pr.impl.row_description()[0].format_code = protocol_data_format::Binary;
    long                     l               = 0;
    std::optional<long long> ll;
    EXPECT_TRUE(rs[0][0].to(l));
    EXPECT_EQ(l, 42);
    if constexpr (sizeof(long) == 8) {
        EXPECT_TRUE(rs[0][0].to(ll));
        EXPECT_EQ(ll, 42);
    }
}

TEST(ResultsetPopulated, ABlankPaddedDateKeepsItsEra) {
    PopulatedResult pr({"d"}, {{"0044-03-15 BC"}, {"0044-03-15 BC  "}, {"0044-03-15 BC more"}});
    pr.impl.row_description()[0].type_oid = oid::bpchar;
    const auto rs                         = pr.rs();
    for (unsigned i : {0, 1})
        EXPECT_EQ(static_cast<int>(rs[i][0].as<qb::date>().year_month_day().year()), -43);
    EXPECT_THROW((void) rs[2][0].as<qb::date>(), error::client_error);
}

TEST(ResultsetPopulated, EveryDateReaderUsesTheColumnFormat) {
    const auto epoch = qb::date::from_ymd(2000, 1, 1);
    for (auto format : {protocol_data_format::Text, protocol_data_format::Binary}) {
        const std::string bytes = format == protocol_data_format::Text ? "2000-01-01" : std::string(4, 0);
        PopulatedResult   pr({"d"}, {{bytes}, {""}}, {false, true});
        auto             &column = pr.impl.row_description()[0];
        column.type_oid          = oid::date;
        column.format_code       = format;
        const auto rs            = pr.rs();
        const auto row           = rs[0];
        EXPECT_EQ(row[0].as<qb::date>(), epoch);
        qb::date positional, field, named, tied;
        row.to(positional);
        EXPECT_EQ(positional, epoch);
        EXPECT_NO_THROW(row[0].to(field));
        EXPECT_EQ(field, epoch);
        EXPECT_NO_THROW(row.to({"d"}, named));
        EXPECT_EQ(named, epoch);
        std::tuple<qb::date> tuple;
        row.to({"d"}, tuple);
        EXPECT_EQ(std::get<0>(tuple), epoch);
        row.to({"d"}, std::tie(tied));
        EXPECT_EQ(tied, epoch);
        std::optional<qb::date> optional;
        EXPECT_NO_THROW(row.to({"d"}, optional));
        EXPECT_EQ(optional, epoch);
        optional = epoch;
        rs[1].to({"d"}, optional);
        EXPECT_FALSE(optional);
        EXPECT_THROW(rs[1].to({"d"}, named), error::value_is_null);
        if (format == protocol_data_format::Binary) {
            column.type_oid = oid::int4;
            EXPECT_THROW(row.to({"d"}, named), error::field_type_mismatch);
        }
    }
}

// 2x2 text result: iterate rows + fields, by-index and by-name access.
TEST(ResultsetPopulated, RowAndFieldAccessByIndexAndName) {
    PopulatedResult pr({"id", "name"}, {{"1", "alice"}, {"2", "bob"}});
    resultset       rs = pr.rs();

    EXPECT_FALSE(rs.empty());
    EXPECT_EQ(rs.size(), 2u);
    EXPECT_EQ(rs.columns_size(), 2u);

    // operator[] by index, field by index and by name.
    EXPECT_EQ(rs[0][0].as<std::string>(), "1");
    EXPECT_EQ(rs[0][1].as<std::string>(), "alice");
    EXPECT_EQ(rs[1]["id"].as<std::string>(), "2");
    EXPECT_EQ(rs[1]["name"].as<std::string>(), "bob");

    // front()/back().
    EXPECT_EQ(rs.front()[1].as<std::string>(), "alice");
    EXPECT_EQ(rs.back()[1].as<std::string>(), "bob");

    // row::empty() is always false for a row in a valid result set.
    EXPECT_FALSE(rs[0].empty());
    EXPECT_EQ(rs[0].size(), 2u);

    // field metadata.
    EXPECT_EQ(rs[0][0].name(), "id");
    EXPECT_EQ(rs[0][1].name(), "name");
    EXPECT_FALSE(rs[0][0].is_null());

    // index_of_name found + npos for missing.
    EXPECT_EQ(rs.index_of_name("name"), 1u);
    EXPECT_EQ(rs.index_of_name("missing"), resultset::npos);
}

// field_handler.h: a field, or a whole row, converted as `field::as()` does; NULL told apart from a value.
TEST(ResultsetPopulated, FieldHandlerConvertsAFieldAndARow) {
    PopulatedResult pr({"id", "name", "score"}, {{"1", "alice", "2.5"}, {"2", "", ""}}, {false, false, false, false, true, true});
    resultset       rs = pr.rs();

    EXPECT_EQ(qb::pg::get<int>(rs[0][0]), 1);
    EXPECT_EQ(qb::pg::get<std::string>(rs[0][1]), "alice");
    EXPECT_EQ(qb::pg::get<std::optional<double>>(rs[0][2]), 2.5);
    EXPECT_EQ(qb::pg::get<std::optional<double>>(rs[1][2]), std::nullopt);
    EXPECT_THROW((void) qb::pg::get<std::string>(rs[1][1]), error::field_is_null);

    int id = 0;
    EXPECT_TRUE(qb::pg::get(rs[1][0], id));
    EXPECT_EQ(id, 2);
    std::string name = "as it was";
    EXPECT_FALSE(qb::pg::get(rs[1][1], name)) << "NULL";
    EXPECT_EQ(name, "as it was");
    std::optional<double> score = 1.0;
    EXPECT_TRUE(qb::pg::get(rs[1][2], score)) << "an optional always succeeds";
    EXPECT_EQ(score, std::nullopt);

    std::tuple<int, std::string, std::optional<double>> values;
    qb::pg::convert_to(rs[0], values);
    EXPECT_EQ(values, (std::tuple<int, std::string, std::optional<double>>{1, "alice", 2.5}));
}

// at() range-checking: valid index returns the row, out-of-range throws.
TEST(ResultsetPopulated, AtThrowsOnOutOfRange) {
    PopulatedResult pr({"id"}, {{"7"}});
    resultset       rs = pr.rs();

    EXPECT_EQ(rs.at(0)[0].as<std::string>(), "7");
    EXPECT_THROW(rs.at(1), std::out_of_range);
    EXPECT_THROW(rs.at(99), std::out_of_range);
}

// Check the index when the field is requested, before any read of its value.
TEST(ResultsetPopulated, RowColumnOutOfRangeThrows) {
    PopulatedResult pr({"a", "b"}, {{"x", "y"}});
    resultset       rs = pr.rs();

    EXPECT_NO_THROW((void) rs[0][1]);
    EXPECT_THROW(rs[0][-1], std::out_of_range);
    EXPECT_THROW(rs[0][2], std::out_of_range);
    EXPECT_THROW(rs[0][100], std::out_of_range);
}

TEST(ResultsetPopulated, OnlyARowWithoutColumnsIsEmpty) {
    PopulatedResult no_columns({}, {{}});
    PopulatedResult one_null({"a"}, {{""}}, {true});
    ASSERT_EQ(no_columns.rs().size(), 1u);
    EXPECT_EQ(no_columns.rs()[0].size(), 0);
    EXPECT_TRUE(no_columns.rs()[0].empty());
    EXPECT_FALSE(one_null.rs()[0].empty());
}

TEST(ResultsetPopulated, OnlyANonNullFieldOfZeroBytesIsEmpty) {
    PopulatedResult pr({"value", "empty", "null"}, {{"x", "", ""}}, {false, false, true});
    resultset       rs = pr.rs();
    EXPECT_FALSE(rs[0][0].empty());
    EXPECT_FALSE(rs[0][1].is_null());
    EXPECT_TRUE(rs[0][1].empty());
    EXPECT_TRUE(rs[0][2].is_null());
    EXPECT_FALSE(rs[0][2].empty());
}

// NULL handling: is_null true/false, and as<optional> yields nullopt for NULL.
TEST(ResultsetPopulated, NullFieldSemantics) {
    // Row 0: ("v", NULL). nulls_flat is per-cell, row-major.
    PopulatedResult pr({"a", "b"}, {{"v", ""}}, {false, true});
    resultset       rs = pr.rs();

    EXPECT_FALSE(rs[0][0].is_null());
    EXPECT_TRUE(rs[0][1].is_null());

    EXPECT_EQ(rs[0][0].as<std::optional<std::string>>().value(), "v");
    EXPECT_FALSE(rs[0][1].as<std::optional<std::string>>().has_value());

    const auto nested = rs[0][0].as<std::optional<std::optional<std::string>>>();
    ASSERT_TRUE(nested.has_value());
    ASSERT_TRUE(nested->has_value());
    EXPECT_EQ(**nested, "v");
    EXPECT_FALSE(rs[0][1].as<std::optional<std::optional<std::string>>>().has_value());

    // as<T>() on a NULL non-nullable target throws value_is_null.
    EXPECT_THROW(rs[0][1].as<std::string>(), qb::pg::error::value_is_null);

    // field::to(optional&) writes nullopt for a NULL field, value otherwise.
    std::optional<std::string> o_null, o_val;
    EXPECT_TRUE(rs[0][1].to(o_null));
    EXPECT_FALSE(o_null.has_value());
    EXPECT_TRUE(rs[0][0].to(o_val));
    ASSERT_TRUE(o_val.has_value());
    EXPECT_EQ(*o_val, "v");
}

// A field is read in one walk to its row (Huly QB-1337): its own bytes wherever it stands, and the refusals of a field that is
// not there, which a row or a description that changed after the field was made can cause.
TEST(ResultsetPopulated, AFieldReadsItsOwnBytesWhereverItStands) {
    PopulatedResult pr({"first", "empty", "null", "long", "last"}, {{"a", "", "", "middle", "z"}, {"", "", "", "", ""}},
                       {false, false, true, false, false, true, false, false, true, false});
    resultset       rs   = pr.rs();
    const auto      read = [&rs](std::size_t row, std::uint16_t column) {
        return rs[row][column].as<std::optional<std::string>>().value_or("NULL");
    };
    EXPECT_EQ((std::vector{read(0, 0), read(0, 1), read(0, 2), read(0, 3), read(0, 4)}),
              (std::vector<std::string>{"a", "", "NULL", "middle", "z"}));
    EXPECT_EQ((std::vector{read(1, 0), read(1, 1), read(1, 2), read(1, 3), read(1, 4)}),
              (std::vector<std::string>{"NULL", "", "", "NULL", ""}));

    const auto last = rs[1][4];
    pr.impl.rows()[1].offsets.pop_back();
    EXPECT_THROW((void) last.as<std::string>(), std::out_of_range);
    pr.impl.rows().pop_back();
    EXPECT_THROW((void) last.as<std::string>(), std::out_of_range);
    EXPECT_THROW((void) last.as<std::optional<std::string>>(), std::out_of_range);
}

// SQL NULL is metadata, not an empty text payload. The primitive optional
// converter treats empty text as disengaged when used without field metadata;
// field::as must preserve the distinction, including resultset::json().
TEST(ResultsetPopulated, OptionalTextPreservesPresentEmptyValue) {
    PopulatedResult pr({"present_empty", "sql_null"}, {{"", ""}}, {false, true});
    resultset       rs = pr.rs();

    EXPECT_FALSE(rs[0][0].is_null());
    EXPECT_TRUE(rs[0][1].is_null());

    const auto present = rs[0][0].as<std::optional<std::string>>();
    EXPECT_TRUE(present.has_value());
    if (present) {
        EXPECT_TRUE(present->empty());
    }
    EXPECT_FALSE(rs[0][1].as<std::optional<std::string>>().has_value());

    const auto nested = rs[0][0].as<std::optional<std::optional<std::string>>>();
    ASSERT_TRUE(nested.has_value());
    ASSERT_TRUE(nested->has_value());
    EXPECT_TRUE((**nested).empty());
    EXPECT_FALSE(rs[0][1].as<std::optional<std::optional<std::string>>>().has_value());

    std::optional<std::string> through_to;
    EXPECT_TRUE(rs[0][0].to(through_to));
    ASSERT_TRUE(through_to.has_value());
    EXPECT_TRUE(through_to->empty());

    const auto json = rs.json();
    ASSERT_EQ(json.size(), 1u);
    EXPECT_EQ(json[0]["present_empty"], "");
    EXPECT_TRUE(json[0]["sql_null"].is_null());
}

// int8 binary bytes are a signed big-endian integer. A requested double must
// use the field OID before wrapping in optional; reinterpreting these bytes as
// IEEE-754 yields a different value while appearing to succeed.
TEST(ResultsetPopulated, OptionalDoubleUsesBinaryColumnOid) {
    std::string one(8, '\0');
    one.back() = '\1';
    PopulatedResult pr({"value"}, {{one}});
    auto           &desc = pr.impl.row_description()[0];
    desc.type_oid        = oid::int8;
    desc.format_code     = protocol_data_format::Binary;
    resultset rs         = pr.rs();

    EXPECT_DOUBLE_EQ(rs[0][0].as<double>(), 1.0);
    const auto optional = rs[0][0].as<std::optional<double>>();
    ASSERT_TRUE(optional.has_value());
    EXPECT_DOUBLE_EQ(*optional, 1.0);

    const auto nested = rs[0][0].as<std::optional<std::optional<double>>>();
    ASSERT_TRUE(nested.has_value());
    ASSERT_TRUE(nested->has_value());
    EXPECT_DOUBLE_EQ(**nested, 1.0);

    std::optional<double> through_to;
    EXPECT_TRUE(rs[0][0].to(through_to));
    ASSERT_TRUE(through_to.has_value());
    EXPECT_DOUBLE_EQ(*through_to, 1.0);
}

namespace {

/// Every type of column the module asks for in binary (type_oid_prefers_binary_result_format), with a value of it.
struct BinaryColumn {
    oid         type;
    std::string hex;
};

const std::string kUuid = "00112233445566778899aabbccddeeff";

/// A one-dimensional array of one element.
std::string
array_of(oid element, std::string const &hex) {
    const auto word = [](std::size_t n) {
        std::string digits(8, '0');
        for (std::size_t i = 8; i-- != 0; n >>= 4)
            digits[i] = "0123456789abcdef"[n & 15];
        return digits;
    };
    return word(1) + word(0) + word(static_cast<std::size_t>(element)) + word(1) + word(1) + word(hex.size() / 2) + hex;
}

std::vector<BinaryColumn>
binary_columns() {
    namespace gt                 = qb::pg::test::gt;
    const std::string five       = "00010000000000000005"; // numeric 5
    const std::string an_object  = "7b2261223a317d";       // {"a":1}
    const std::string an_instant = gt::temporal::ts_2024_03_15;
    return {
        {oid::boolean, "01"},
        {oid::int2, "0005"},
        {oid::int4, "00000005"},
        {oid::int8, "0000000000000005"},
        {oid::float4, "3fc00000"},
        {oid::float8, "3ff8000000000000"},
        {oid::numeric, five},
        {oid::bytea, "7b2261223a313233343536373839307d"}, // {"a":1234567890}: a text of JSON, and the octets of a uuid
        {oid::uuid, kUuid},
        {oid::jsonb, "01" + an_object},
        {oid::timestamp, an_instant},
        {oid::timestamptz, an_instant},
        {oid::date, gt::temporal::date_2024_03_15},
        {oid::time, gt::temporal::time_14_30_45},
        {oid::timetz, gt::temporal::timetz_14_30_45_p02},
        {oid::interval, "00000000000000000000000100000000"}, // one day
        {oid::boolean_array, array_of(oid::boolean, "01")},
        {oid::int2_array, array_of(oid::int2, "0005")},
        {oid::int4_array, array_of(oid::int4, "00000005")},
        {oid::int8_array, array_of(oid::int8, "0000000000000005")},
        {oid::float4_array, array_of(oid::float4, "3fc00000")},
        {oid::float8_array, array_of(oid::float8, "3ff8000000000000")},
        {oid::text_array, array_of(oid::text, "6869")},
        {oid::uuid_array, array_of(oid::uuid, kUuid)},
        {oid::timestamptz_array, array_of(oid::timestamptz, an_instant)},
        {oid::numeric_array, array_of(oid::numeric, five)},
        {oid::json_array, array_of(oid::json, an_object)},
        {oid::jsonb_array, array_of(oid::jsonb, "01" + an_object)},
    };
}

/// A result of one row and one column, named "total", in binary.
struct BinaryResult : PopulatedResult {
    explicit BinaryResult(BinaryColumn const &column)
        : PopulatedResult({"total"}, {{octets(column.hex)}}) {
        impl.row_description()[0].type_oid    = column.type;
        impl.row_description()[0].format_code = protocol_data_format::Binary;
    }

    static std::string
    octets(std::string const &hex) {
        const auto bytes = qb::pg::test::hex_to_bytes(hex);
        return {bytes.begin(), bytes.end()};
    }

    template <typename T>
    T
    as() {
        return rs()[0][0].as<T>();
    }
};

/// Reads every binary column as a T, as an optional and through to(): those of @p read give a value, the others are refused by
/// their name and their type.
template <typename T>
void
reads_only(std::vector<oid> const &read) {
    for (auto const &column : binary_columns()) {
        std::ostringstream type;
        type << column.type;
        SCOPED_TRACE("column of type " + type.str());
        BinaryResult result(column);
        if (std::find(read.begin(), read.end(), column.type) != read.end()) {
            EXPECT_NO_THROW((void) result.as<T>());
            EXPECT_NO_THROW((void) result.as<std::optional<T>>());
            continue;
        }
        EXPECT_THROW((void) result.as<std::optional<T>>(), error::field_type_mismatch);
        T value{};
        EXPECT_THROW((void) result.rs()[0][0].to(value), error::db_error);
        try {
            (void) result.as<T>();
            ADD_FAILURE() << "read as a value of another type";
        } catch (error::field_type_mismatch const &e) {
            const std::string text = e.what();
            EXPECT_NE(text.find("total is of type " + type.str()), std::string::npos) << text;
        }
    }
}

/// The same for a vector of T, whose element may be NULL or not: a column that is no array is refused by its name, an array
/// of another element by the element's type.
template <typename T>
void
array_reads_only(std::vector<oid> const &read) {
    for (auto const &column : binary_columns()) {
        std::ostringstream type;
        type << column.type;
        SCOPED_TRACE("column of type " + type.str());
        BinaryResult result(column);
        if (std::find(read.begin(), read.end(), column.type) != read.end()) {
            EXPECT_EQ(result.as<std::vector<T>>().size(), 1u);
            EXPECT_EQ(result.as<std::vector<std::optional<T>>>().size(), 1u);
        } else {
            EXPECT_THROW((void) result.as<std::vector<T>>(), error::field_type_mismatch);
            EXPECT_THROW((void) result.as<std::vector<std::optional<T>>>(), error::field_type_mismatch);
        }
    }
}

} // namespace

// The octets of a column of one type are some value of another: 5 as numeric read as a bigint is 281474976710656. Each C++
// type says which columns it is read from, and any other is refused.
TEST(BinaryColumnType, AScalarIsReadFromTheColumnsThatHoldItsValues) {
    const std::vector<oid> integers{oid::int2, oid::int4, oid::int8};
    const std::vector<oid> numbers{oid::int2, oid::int4, oid::int8, oid::float4, oid::float8, oid::numeric};
    reads_only<short>(integers);
    reads_only<int>(integers);
    reads_only<long>(integers);
    reads_only<long long>(integers);
    reads_only<float>(numbers);
    reads_only<double>(numbers);
    reads_only<bool>({oid::boolean});
    reads_only<numeric>({oid::numeric});
    reads_only<qb::uuid>({oid::uuid, oid::bytea});
    reads_only<qb::jsonb>({oid::jsonb});
    reads_only<qb::json>({oid::bytea}); // a json column comes as text
    reads_only<qb::wall_time>({oid::timestamp, oid::timestamptz});
    reads_only<qb::date>({oid::date});
    reads_only<qb::time_of_day>({oid::time});
    reads_only<qb::time_of_day_tz>({oid::timetz});
    reads_only<qb::calendar_interval>({oid::interval});
    reads_only<std::chrono::seconds>({oid::interval});
}

TEST(BinaryColumnType, AnArrayIsReadByTheTypeOfItsElements) {
    const std::vector<oid> integers{oid::int2_array, oid::int4_array, oid::int8_array};
    const std::vector<oid> numbers{oid::int2_array, oid::int4_array, oid::int8_array, oid::float4_array, oid::float8_array, oid::numeric_array};
    array_reads_only<smallint>(integers);
    array_reads_only<integer>(integers);
    array_reads_only<long>(integers);
    array_reads_only<long long>(integers);
    array_reads_only<float>(numbers);
    array_reads_only<double>(numbers);
    array_reads_only<bool>({oid::boolean_array});
    array_reads_only<numeric>({oid::numeric_array});
    array_reads_only<qb::uuid>({oid::uuid_array});
    array_reads_only<qb::wall_time>({oid::timestamptz_array});
    array_reads_only<qb::json>({oid::json_array});
    array_reads_only<qb::jsonb>({oid::jsonb_array});
    array_reads_only<std::string>(
        {oid::boolean_array, oid::int2_array, oid::int4_array, oid::int8_array, oid::float4_array, oid::float8_array, oid::text_array,
         oid::uuid_array, oid::timestamptz_array, oid::numeric_array, oid::json_array, oid::jsonb_array}); // the octets of each element
}

// The octets of a column of any type, as they came: what std::string and the vectors of octets are for.
TEST(BinaryColumnType, AStringAndAVectorOfOctetsReadAnyColumn) {
    for (auto const &column : binary_columns()) {
        BinaryResult      result(column);
        const std::string octets = BinaryResult::octets(column.hex);
        EXPECT_EQ(result.as<std::string>(), octets);
        const auto bytes = result.as<bytea>();
        EXPECT_EQ(std::string(bytes.begin(), bytes.end()), octets);
        EXPECT_EQ(result.as<std::vector<std::byte>>().size(), octets.size());
    }
}

TEST(BinaryColumnType, ANumberOfAnotherWidthIsReadByItsValue) {
    EXPECT_EQ(BinaryResult({oid::int4, "fffffffb"}).as<std::int64_t>(), -5);
    EXPECT_EQ(BinaryResult({oid::int2, "fffb"}).as<std::int64_t>(), -5);
    EXPECT_EQ(BinaryResult({oid::int4, "fffffffb"}).as<short>(), -5);
    EXPECT_EQ(BinaryResult({oid::int8, "fffffffffffffffb"}).as<short>(), -5);
    EXPECT_THROW((void) BinaryResult({oid::int4, "00011170"}).as<short>(), std::runtime_error); // 70000
    EXPECT_EQ(BinaryResult({oid::int4_array, array_of(oid::int4, "fffffffb")}).as<std::vector<std::int64_t>>(), std::vector<std::int64_t>{-5});
    EXPECT_THROW((void) BinaryResult({oid::int8_array, array_of(oid::int8, "0000000080000000")}).as<std::vector<int>>(), std::runtime_error);
    EXPECT_EQ(BinaryResult({oid::float4_array, array_of(oid::float4, "3fc00000")}).as<std::vector<double>>(), std::vector<double>{1.5});
    EXPECT_EQ(BinaryResult({oid::float8_array, array_of(oid::float8, "3ff8000000000000")}).as<std::vector<float>>(), std::vector<float>{1.5f});
    EXPECT_EQ(BinaryResult({oid::numeric_array, array_of(oid::numeric, "00010000000000000005")}).as<std::vector<double>>(),
              std::vector<double>{5.});
}

TEST(BinaryColumnType, ABytesColumnIsAUuidOfSixteenOctetsOrATextOfJson) {
    BinaryResult octets({oid::bytea, kUuid});
    EXPECT_EQ(octets.as<qb::uuid>(), BinaryResult({oid::uuid, kUuid}).as<qb::uuid>());
    EXPECT_THROW((void) octets.as<qb::json>(), std::runtime_error);
    EXPECT_THROW((void) octets.as<qb::jsonb>(), error::field_type_mismatch);
    EXPECT_EQ(BinaryResult({oid::bytea, "7b2261223a317d"}).as<qb::json>(), qb::json({{"a", 1}}));
    for (std::string const &other : {std::string(), kUuid.substr(2), kUuid + "00"})
        EXPECT_THROW((void) BinaryResult({oid::bytea, other}).as<qb::uuid>(), std::runtime_error) << other;
}

TEST(BinaryColumnType, TheRefusalSaysWhatTheColumnIsAndWhatTheTypeReads) {
    BinaryResult sum({oid::numeric, "00010000000000000005"});
    try {
        (void) sum.as<std::int64_t>();
        FAIL() << "a numeric read as a bigint";
    } catch (error::field_type_mismatch const &e) {
        EXPECT_STREQ(e.what(), "Type conversion error: total is of type numeric; the C++ type asked for is read from int4, int8 or int2: "
                               "cast it in the query, or read it as the type it has");
    }
    // A type the module never asks for in binary, which a binary cursor sends, is read as in 3.3.0; so is a type not given.
    for (oid const other : {static_cast<oid>(99999), static_cast<oid>(0), oid::oid_t, oid::text, oid::json})
        EXPECT_EQ(BinaryResult({other, "00000005"}).as<int>(), 5);
}

// What a value that is not one of its type throws: the module's own error, as its text does (Huly QB-1334).
TEST(BinaryColumnType, AValueThatDoesNotConvertIsAClientError) {
    EXPECT_THROW((void) BinaryResult({oid::int2, "00"}).as<short>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::int4, "00"}).as<int>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::int8, "00"}).as<std::int64_t>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::float4, "00"}).as<float>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::float8, "00"}).as<double>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::boolean, ""}).as<bool>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::uuid, "00"}).as<qb::uuid>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::timestamptz, "00"}).as<qb::wall_time>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::interval, "00"}).as<std::chrono::seconds>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::interval, "00"}).as<qb::calendar_interval>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::int8, "0000000080000000"}).as<int>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::int4, "00011170"}).as<short>(), error::client_error);
    EXPECT_THROW((void) BinaryResult({oid::int8_array, array_of(oid::int8, "0000000080000000")}).as<std::vector<int>>(), error::client_error);
}

// Malformed JSON is the module's too, and no client_error: that is a number a qb::jsonb does not hold.
TEST(BinaryColumnType, MalformedJsonIsADatabaseError) {
    auto const thrown = [](auto const &convert) {
        try {
            (void) convert();
        } catch (error::client_error const &) {
            return "client_error";
        } catch (error::db_error const &) {
            return "db_error";
        } catch (std::exception const &) {
            return "another";
        }
        return "nothing";
    };
    EXPECT_STREQ(thrown([] { return BinaryResult({oid::bytea, "7b"}).as<qb::json>(); }), "db_error");
    EXPECT_STREQ(thrown([] { return BinaryResult({oid::jsonb, "01"}).as<qb::jsonb>(); }), "db_error");
    EXPECT_STREQ(thrown([] { return BinaryResult({oid::jsonb, "017b"}).as<qb::jsonb>(); }), "db_error");
    EXPECT_STREQ(thrown([] { return TypeConverter<qb::json>::from_text("{"); }), "db_error");
    EXPECT_STREQ(thrown([] { return TypeConverter<qb::jsonb>::from_text("{"); }), "db_error");
    EXPECT_STREQ(thrown([] { return TypeConverter<qb::jsonb>::from_text("1e400"); }), "client_error");
}

// A program that caught client_error for a conversion catches this one, and the reverse.
TEST(BinaryColumnType, TheRefusalIsAClientError) {
    BinaryResult id({oid::uuid, kUuid});
    EXPECT_THROW((void) id.as<double>(), error::client_error);
    EXPECT_THROW((void) id.as<double>(), error::field_type_mismatch);
    try {
        (void) id.as<bool>();
        FAIL() << "a uuid read as a bool";
    } catch (error::client_error const &e) {
        EXPECT_EQ(std::string(e.what()).rfind("Type conversion error: ", 0), 0u) << e.what();
        EXPECT_EQ(e.code, "00000");
    }
}

// field::view()/text() zero-copy accessors: bytes for a value, empty for NULL.
TEST(ResultsetPopulated, FieldViewAndText) {
    PopulatedResult pr({"a", "b"}, {{"hello", ""}}, {false, true});
    resultset       rs = pr.rs();

    EXPECT_EQ(rs[0][0].text(), "hello");
    EXPECT_EQ(rs[0][0].view().size(), 5u);

    // NULL field -> empty view/text (sz == 0 branch).
    EXPECT_TRUE(rs[0][1].text().empty());
    EXPECT_TRUE(rs[0][1].view().empty());
}

// row::to(targets...) multi-target write, and row::as<std::tuple<...>>.
TEST(ResultsetPopulated, RowToMultiTargetAndAsTuple) {
    PopulatedResult pr({"id", "name"}, {{"42", "zoe"}});
    resultset       rs = pr.rs();

    // Variadic to(T&...).
    std::string id, name;
    rs[0].to(id, name);
    EXPECT_EQ(id, "42");
    EXPECT_EQ(name, "zoe");

    // as<std::tuple<...>> -> structured bindings.
    auto [tid, tname] = rs[0].as<std::tuple<std::string, std::string>>();
    EXPECT_EQ(tid, "42");
    EXPECT_EQ(tname, "zoe");

    // to(initializer_list<names>, targets...) by-name multi-target.
    std::string only_name;
    rs[0].to({"name"}, only_name);
    EXPECT_EQ(only_name, "zoe");
}

TEST(ResultsetPopulated, NamedRowToRejectsTooFewNamesBeforeWritingTargets) {
    PopulatedResult pr({"id", "name"}, {{"42", "zoe"}});
    resultset       rs = pr.rs();

    auto check_short_names = [&](std::initializer_list<std::string> names) {
        std::string id   = "old-id";
        std::string name = "old-name";
        EXPECT_THROW((rs[0].to<std::string, std::string>(names, id, name)), error::db_error);
        EXPECT_EQ(id, "old-id");
        EXPECT_EQ(name, "old-name");

        std::tuple<std::string, std::string> tuple{"old-id", "old-name"};
        EXPECT_THROW((rs[0].to<std::string, std::string>(names, tuple)), error::db_error);
        EXPECT_EQ(tuple, std::make_tuple("old-id", "old-name"));

        EXPECT_THROW((rs[0].to<std::string, std::string>(names, std::tie(id, name))), error::db_error);
        EXPECT_EQ(id, "old-id");
        EXPECT_EQ(name, "old-name");
    };
    check_short_names({});
    check_short_names({"id"});

    std::string unchanged_id = "old-id", unchanged_name = "old-name";
    EXPECT_THROW(rs[0].to({"id"}, unchanged_id, unchanged_name), error::db_error);
    EXPECT_EQ(unchanged_id, "old-id");
    EXPECT_EQ(unchanged_name, "old-name");

    std::string id, name;
    rs[0].to({"id", "name"}, id, name);
    EXPECT_EQ(id, "42");
    EXPECT_EQ(name, "zoe");
}

// Forward row iteration drives const_row_iterator::advance/compare/operator*.
TEST(ResultsetPopulated, RowIterationForward) {
    PopulatedResult pr({"id"}, {{"a"}, {"b"}, {"c"}});
    resultset       rs = pr.rs();

    std::string fwd;
    for (auto const &row : rs)
        fwd += row[0].as<std::string>();
    EXPECT_EQ(fwd, "abc");

    // begin()+distance / iterator comparison + post/pre-increment.
    auto b = rs.begin();
    auto e = rs.end();
    EXPECT_EQ(std::distance(b, e), 3);
    EXPECT_TRUE(b != e);
    auto b2 = rs.begin();
    EXPECT_TRUE(b == b2);
    auto b3 = b++;
    EXPECT_TRUE(b3 == b2);
    EXPECT_TRUE(b != b2);
}

// Forward field iteration drives const_field_iterator::advance/compare/operator*.
TEST(ResultsetPopulated, FieldIterationForward) {
    PopulatedResult pr({"a", "b", "c"}, {{"1", "2", "3"}});
    resultset       rs  = pr.rs();
    resultset::row  row = rs[0];

    std::string fwd;
    for (auto const &f : row)
        fwd += f.as<std::string>();
    EXPECT_EQ(fwd, "123");

    EXPECT_EQ(std::distance(row.begin(), row.end()), 3);
    EXPECT_TRUE(row.begin() != row.end());
}

// Reverse row iteration drives resultset::rbegin()/rend() (const_reverse_iterator).
TEST(ResultsetPopulated, RowIterationReverse) {
    PopulatedResult pr({"id"}, {{"a"}, {"b"}, {"c"}});
    resultset       rs = pr.rs();

    std::string rev;
    for (auto it = rs.rbegin(); it != rs.rend(); ++it)
        rev += (*it)[0].as<std::string>();
    EXPECT_EQ(rev, "cba");
    EXPECT_EQ(std::distance(rs.rbegin(), rs.rend()), 3);
}

// Reverse field iteration drives row::rbegin()/rend().
TEST(ResultsetPopulated, FieldIterationReverse) {
    PopulatedResult pr({"a", "b", "c"}, {{"1", "2", "3"}});
    resultset       rs  = pr.rs();
    resultset::row  row = rs[0];

    std::string rev;
    for (auto it = row.rbegin(); it != row.rend(); ++it)
        rev += (*it).as<std::string>();
    EXPECT_EQ(rev, "321");
}

// resultset::field(name) linear search: found returns the description, missing throws.
TEST(ResultsetPopulated, FieldDescriptionByNameAndMissingThrows) {
    PopulatedResult pr({"alpha", "beta"}, {{"1", "2"}});
    resultset       rs = pr.rs();

    EXPECT_EQ(rs.field("beta").name, "beta");
    EXPECT_EQ(rs.field(0).name, "alpha");
    EXPECT_EQ(rs.field_name(1), "beta");
    EXPECT_THROW(rs.field("nope"), std::runtime_error);
}

// The tags of "BEGIN; UPDATE ...; COMMIT" sent as one text, then of a text that ends with a two-word tag.
TEST(ResultsetPopulated, TheCountIsThatOfTheLastCommandThatCountsRows) {
    PopulatedResult pr({"id"}, {{"1"}});
    resultset       rs    = pr.rs();
    const auto      after = [&](const char *tag) {
        pr.impl.set_command_tag(tag);
        return rs.rows_affected();
    };
    EXPECT_EQ(after("BEGIN"), 0);
    EXPECT_EQ(after("UPDATE 3"), 3);
    EXPECT_EQ(after("COMMIT"), 3);
    EXPECT_EQ(after("CREATE TABLE"), 3);
    EXPECT_EQ(after("INSERT 0 5"), 5);
    EXPECT_EQ(after("DELETE 0"), 0);
}

// rows_affected + command tag parsing, and deep_snapshot of a populated set.
TEST(ResultsetPopulated, RowsAffectedAndDeepSnapshot) {
    PopulatedResult pr({"id"}, {{"1"}, {"2"}});
    pr.impl.set_command_tag("SELECT 2");
    resultset rs = pr.rs();
    EXPECT_EQ(rs.rows_affected(), 2);

    // deep_snapshot owns a fresh copy that survives independently.
    resultset snap = rs.deep_snapshot();
    EXPECT_EQ(snap.size(), 2u);
    EXPECT_EQ(snap[0][0].as<std::string>(), "1");
    EXPECT_EQ(snap[1][0].as<std::string>(), "2");
    EXPECT_EQ(snap.rows_affected(), 2);
}

// Lightweight accessor / iterator-default surface that the higher-level tests above
// never touch directly: resultset operator bool / operator!, row::row_index,
// row::index_of_name, field::row_index / field::field_index, operator-(row,row), and
// the default-constructed const_row_iterator / const_field_iterator valid() == false.
TEST(ResultsetPopulated, AccessorAndIteratorDefaultSurface) {
    PopulatedResult pr({"id", "name"}, {{"1", "a"}, {"2", "b"}, {"3", "c"}});
    resultset       rs = pr.rs();

    // operator bool / operator! on a non-empty set.
    EXPECT_TRUE(static_cast<bool>(rs));
    EXPECT_FALSE(!rs);

    // row::row_index reflects each row's ordinal; operator-(row,row) is the index delta.
    resultset::row r0 = rs[0];
    resultset::row r2 = rs[2];
    EXPECT_EQ(r0.row_index(), 0u);
    EXPECT_EQ(r2.row_index(), 2u);
    EXPECT_EQ(r2 - r0, 2);

    // row::index_of_name delegates to the resultset (found + npos).
    EXPECT_EQ(r0.index_of_name("name"), 1u);
    EXPECT_EQ(r0.index_of_name("nope"), resultset::npos);

    // field::row_index / field::field_index carry the field's coordinates.
    resultset::row::value_type f = r2[1]; // row 2 == {"3","c"}, column 1 == "c"
    EXPECT_EQ(f.row_index(), 2u);
    EXPECT_EQ(f.field_index(), 1u);
    EXPECT_EQ(f.as<std::string>(), "c");

    // Default-constructed iterators are invalid (no backing resultset).
    resultset::const_row_iterator   dead_row{};
    resultset::const_field_iterator dead_field{};
    EXPECT_FALSE(dead_row.valid());
    EXPECT_FALSE(dead_field.valid());
}

TEST(ResultsetPopulated, RowOrdinalDoesNotNarrowAt32768) {
    PopulatedResult pr({"value"}, std::vector<std::vector<std::string>>(32769, {"x"}));
    resultset       rs = pr.rs();

    EXPECT_EQ(rs[32767].row_index(), 32767u);
    EXPECT_EQ(rs[32768].row_index(), 32768u);
    EXPECT_EQ(rs[32768][0].row_index(), 32768u);
    EXPECT_EQ(rs[32768] - rs[32767], 1);
    EXPECT_EQ(rs[32768] - rs[0], 32768);
    EXPECT_EQ(rs[32767] - rs[32768], -1);
}

// A row ordinal is a resultset::size_type (32-bit unsigned), so the difference of two spans
// +-(2^32 - 1) -- more than a 32-bit difference_type holds (Huly QB-986): past INT32_MAX the
// ordinals wrapped negative and the subtraction overflowed. The container's difference_type is
// its iterator's. These rows carry an ordinal and no result set: no row is allocated.
TEST(ResultsetPopulated, RowDifferenceSpansTheWholeOrdinalRange) {
    struct ordinal_row : resultset::row {
        explicit ordinal_row(resultset::size_type ordinal)
            : resultset::row(nullptr, ordinal) {}
    };
    const auto delta = [](resultset::size_type a, resultset::size_type b) {
        return static_cast<long long>(ordinal_row{a} - ordinal_row{b});
    };
    constexpr resultset::size_type last  = std::numeric_limits<resultset::size_type>::max();
    constexpr resultset::size_type above = resultset::size_type{std::numeric_limits<std::int32_t>::max()} + 1;

    constexpr bool container_matches_iterator =
        std::is_same_v<resultset::difference_type, std::iterator_traits<resultset::const_iterator>::difference_type>;
    constexpr bool row_matches_container = std::is_same_v<resultset::row::difference_type, resultset::difference_type>;
    EXPECT_TRUE(container_matches_iterator);
    EXPECT_TRUE(row_matches_container);
    EXPECT_EQ(delta(last, 0), 4294967295LL);
    EXPECT_EQ(delta(0, last), -4294967295LL);
    EXPECT_EQ(delta(last, last - 1), 1);
    EXPECT_EQ(delta(above, above - 1), 1);
    EXPECT_EQ(delta(above, 0), 2147483648LL);
    EXPECT_EQ(delta(0, above), -2147483648LL);
    EXPECT_EQ(delta(above, 1), 2147483647LL);
    EXPECT_EQ(delta(1, above), -2147483647LL);
}

TEST(ResultsetPopulated, InputBufferSeekFromEndUsesPastLastPosition) {
    std::vector<char>               bytes{'a', 'b', 'c'};
    qb::util::input_iterator_buffer buffer(bytes.cbegin(), bytes.cend());

    EXPECT_EQ(buffer.pubseekoff(0, std::ios_base::end, std::ios_base::in), std::streampos(3));
    EXPECT_EQ(buffer.sgetc(), std::char_traits<char>::eof());
    EXPECT_EQ(buffer.pubseekoff(-1, std::ios_base::end, std::ios_base::in), std::streampos(2));
    EXPECT_EQ(buffer.sgetc(), 'c');
    EXPECT_EQ(buffer.pubseekoff(-1, std::ios_base::cur, std::ios_base::in), std::streampos(1));
    EXPECT_EQ(buffer.sgetc(), 'b');
    EXPECT_EQ(buffer.pubseekoff(-4, std::ios_base::end, std::ios_base::in), std::streampos(-1));
    EXPECT_EQ(buffer.sgetc(), 'b');
    EXPECT_EQ(buffer.pubseekpos(3, std::ios_base::in), std::streampos(3));
    EXPECT_EQ(buffer.sgetc(), std::char_traits<char>::eof());
    EXPECT_EQ(buffer.pubseekoff(1, std::ios_base::end, std::ios_base::in), std::streampos(-1));
    EXPECT_EQ(buffer.sgetc(), std::char_traits<char>::eof());

    std::istream stream(&buffer);
    stream.seekg(0, std::ios_base::beg);
    EXPECT_EQ(stream.get(), 'a');
    stream.seekg(0, std::ios_base::end);
    EXPECT_EQ(stream.tellg(), std::streampos(3));
    EXPECT_EQ(stream.peek(), std::char_traits<char>::eof());
    stream.clear();
    stream.seekg(-1, std::ios_base::end);
    EXPECT_EQ(stream.get(), 'c');

    std::vector<char>               empty;
    qb::util::input_iterator_buffer empty_buffer(empty.cbegin(), empty.cend());
    EXPECT_EQ(empty_buffer.pubseekoff(0, std::ios_base::end, std::ios_base::in), std::streampos(0));
    EXPECT_EQ(empty_buffer.sgetc(), std::char_traits<char>::eof());
    EXPECT_EQ(empty_buffer.pubseekoff(-1, std::ios_base::end, std::ios_base::in), std::streampos(-1));
}

// resultset::json() materializes rows as an array of {name: value-or-null}.
TEST(ResultsetPopulated, JsonSerialization) {
    const std::string long_text(256, 'x');
    const qb::json    expected =
        qb::json::array({qb::json{{"id", "1"}, {"name", nullptr}, {"note", ""}}, qb::json{{"id", "2"}, {"name", long_text}, {"note", "tail"}}});
    qb::json first;
    qb::json second;
    {
        PopulatedResult pr({"id", "name", "note"}, {{"1", "", ""}, {"2", long_text, "tail"}}, {false, true, false, false, false, false});
        const resultset rs = pr.rs();
        first              = rs.json();
        second             = rs.json();
        EXPECT_EQ(first, expected);
        EXPECT_EQ(second, expected);

        // Repeated exports must not consume the borrowed source rows or metadata.
        ASSERT_EQ(rs.size(), 2u);
        ASSERT_EQ(rs.columns_size(), 3u);
        EXPECT_EQ(rs.field_name(0), "id");
        EXPECT_EQ(rs.field_name(1), "name");
        EXPECT_EQ(rs.field_name(2), "note");
        EXPECT_EQ(rs[0][0].as<std::string>(), "1");
        EXPECT_TRUE(rs[0][1].is_null());
        EXPECT_EQ(rs[0][2].as<std::string>(), "");
        EXPECT_EQ(rs[1][0].as<std::string>(), "2");
        EXPECT_EQ(rs[1][1].as<std::string>(), long_text);
        EXPECT_EQ(rs[1][2].as<std::string>(), "tail");
    }
    // Both projections own their rows and long strings after the source dies.
    EXPECT_EQ(first, expected);
    EXPECT_EQ(second, expected);
    first[0]["id"] = "changed";
    EXPECT_EQ(second, expected);
}

// Every value below is a PostgreSQL *_send() payload (without the protocol length
// prefix). json() promises strings, so the expected values are the text spellings,
// never the raw binary buffer interpreted as a std::string.
TEST(ResultsetPopulated, JsonSerializationBinaryColumns) {
    using qb::pg::test::hex_to_bytes;
    struct Cell {
        const char *name;
        oid         type;
        const char *hex;
        const char *text;
    };
    const Cell cells[] = {
        {"bool", oid::boolean, "01", "t"},
        {"int2", oid::int2, "3039", "12345"},
        {"int4", oid::int4, "fffffff9", "-7"},
        {"int8", oid::int8, "0000000000000001", "1"},
        {"float4", oid::float4, "3fc00000", "1.5"},
        {"float8", oid::float8, "3ff8000000000000", "1.5"},
        {"numeric", oid::numeric, "000200000000000404d2162e", "1234.5678"},
        {"bytea", oid::bytea, "dead", "\\xdead"},
        {"uuid", oid::uuid, "550e8400e29b41d4a716446655440000", "550e8400-e29b-41d4-a716-446655440000"},
        {"jsonb", oid::jsonb, "017b2261223a317d", "{\"a\":1}"},
        {"date", oid::date, qb::pg::test::gt::temporal::date_2024_03_15, "2024-03-15"},
        {"time", oid::time, qb::pg::test::gt::temporal::time_14_30_45, "14:30:45.123456"},
        {"timetz", oid::timetz, qb::pg::test::gt::temporal::timetz_14_30_45_p02, "14:30:45+02"},
        {"timestamp", oid::timestamp, qb::pg::test::gt::temporal::ts_2024_03_15, "2024-03-15 14:30:45.123456"},
        {"timestamptz", oid::timestamptz, qb::pg::test::gt::temporal::ts_2024_03_15, "2024-03-15 14:30:45.123456+00"},
        {"interval", oid::interval, "00000000000000000000000100000000", "1 day"},
        {"int4_array", oid::int4_array, qb::pg::test::gt::array::int4_1_null_3, "{1,NULL,3}"},
        {"text_array", oid::text_array, qb::pg::test::gt::array::text_apple_banana, "{apple,banana}"},
        {"text_array_null", oid::text_array, "00000001000000010000001900000003000000010000000361206200000003632264ffffffff",
         "{\"a b\",\"c\\\"d\",NULL}"},
        {"uuid_array", oid::uuid_array, "000000010000000100000b8600000002fffffffe0000001000112233445566778899aabbccddeeffffffffff",
         "[-2:-1]={00112233-4455-6677-8899-aabbccddeeff,NULL}"},
        {"timestamptz_array", oid::timestamptz_array, "0000000100000001000004a00000000200000001000000080000000000000000ffffffff",
         "{\"2000-01-01 00:00:00+00\",NULL}"},
        {"numeric_array", oid::numeric_array, "0000000100000001000006a400000002000000000000000a0001000000000000002affffffff",
         "[0:1]={42,NULL}"},
    };

    std::vector<std::string> names;
    std::vector<std::string> values;
    for (const Cell &cell : cells) {
        names.emplace_back(cell.name);
        const auto bytes = hex_to_bytes(cell.hex);
        values.emplace_back(bytes.begin(), bytes.end());
    }
    PopulatedResult pr(std::move(names), {std::move(values)});
    for (std::size_t i = 0; i < std::size(cells); ++i) {
        pr.impl.row_description()[i].type_oid    = cells[i].type;
        pr.impl.row_description()[i].format_code = protocol_data_format::Binary;
    }
    resultset  rs     = pr.rs();
    const auto result = rs.json();
    for (const Cell &cell : cells)
        EXPECT_EQ(result[0][cell.name], cell.text) << cell.name;
}

TEST(ResultsetPopulated, JsonFractions) {
    struct Cell {
        oid         type;
        const char *hex;
        const char *expected;
    };
    const Cell cells[] = {
        {oid::time, "0000000c2a0b6f40", "14:30:45"},
        {oid::time, "0000000c2a131060", "14:30:45.5"},
        {oid::time, "0000000c2a0d4400", "14:30:45.12"},
        {oid::time, "0000000c2a0b6f41", "14:30:45.000001"},
        {oid::time, "0000000000000000", "00:00:00"},
        {oid::time, "000000141dd76000", "24:00:00"},
        {oid::time, "000000141dd75fff", "23:59:59.999999"},
        {oid::timetz, "0000000c2a131060ffffb2a8", "14:30:45.5+05:30"},
        {oid::timestamp, "0002b6b29f366f40", "2024-03-15 14:30:45"},
        {oid::timestamp, "0002b6b29f3e1060", "2024-03-15 14:30:45.5"},
        {oid::timestamp, "0002b6b29f384400", "2024-03-15 14:30:45.12"},
        {oid::timestamp, "0002b6b29f366f41", "2024-03-15 14:30:45.000001"},
        {oid::timestamp, "0002b6b29f385180", "2024-03-15 14:30:45.123456"},
        {oid::timestamp_array, "00000001000000010000045a0000000200000001000000080002b6b29f3e1060ffffffff", "{\"2024-03-15 14:30:45.5\",NULL}"},
        {oid::timestamptz, "0002b6b29f366f40", "2024-03-15 14:30:45+00"},
        {oid::timestamptz, "0002b6b29f3e1060", "2024-03-15 14:30:45.5+00"},
        {oid::timestamptz, "0002b6b29f384400", "2024-03-15 14:30:45.12+00"},
        {oid::timestamptz, "0002b6b29f366f41", "2024-03-15 14:30:45.000001+00"},
        {oid::timestamptz, "0002b6b29f385180", "2024-03-15 14:30:45.123456+00"},
        {oid::timestamptz_array, "0000000100000001000004a00000000200000001000000080002b6b29f3e1060ffffffff",
         "{\"2024-03-15 14:30:45.5+00\",NULL}"},
        {oid::timestamptz, "ff1af9e8fb46d000", "0044-03-15 12:00:00+00 BC"},
        {oid::time_array, "00000001000000010000043b0000000200000001000000080000000c2a131060ffffffff", "{14:30:45.5,NULL}"},
    };
    for (const auto &cell : cells) {
        SCOPED_TRACE(cell.expected);
        const auto      bytes = qb::pg::test::hex_to_bytes(cell.hex);
        PopulatedResult pr({"value"}, {{std::string(bytes.begin(), bytes.end())}});
        auto           &field = pr.impl.row_description()[0];
        field.type_oid        = cell.type;
        field.format_code     = protocol_data_format::Binary;
        EXPECT_NO_THROW(EXPECT_EQ(pr.rs().json()[0]["value"], cell.expected));
    }

    EXPECT_EQ(TypeConverter<qb::time_of_day>::to_text(qb::time_of_day::from_micros(500000)), "00:00:00.500000");
    EXPECT_EQ(TypeConverter<qb::wall_time>::to_text(qb::wall_time{std::chrono::milliseconds{500}}), "1970-01-01 00:00:00.500000+00");
}

// A date in json() is written from its value, not through qb::wall_time, which holds neither every date PostgreSQL does nor its
// infinities: each row has its text, the same on every platform (Huly QB-1284). '9999-12-31' was the year 1816 on Linux. The text is
// PostgreSQL's own in a session in UTC, that of the column read in text: a day before the year 1 is "BC", not a year below 0.
TEST(ResultsetPopulated, JsonSerializationWritesEveryDatePostgresHolds) {
    using qb::pg::test::hex_to_bytes;
    struct Cell {
        oid         type;
        const char *hex;
        const char *text;
    };
    const Cell cells[] = {
        {oid::timestamp, "0380e6f773642000", "9999-12-31 00:00:00"},
        {oid::timestamptz, "0380e6f773642000", "9999-12-31 00:00:00+00"},
        {oid::timestamptz, "0380e70b913b7fff", "9999-12-31 23:59:59.999999+00"},
        {oid::timestamptz, "7fffff5bb3b29fff", "294276-12-31 23:59:59.999999+00"},
        {oid::timestamptz, "fd0f7cc1411fa000", "4714-11-24 00:00:00+00 BC"},
        {oid::timestamp, "fd0f7cc1411fa000", "4714-11-24 00:00:00 BC"},
        {oid::timestamptz, "ff1af9e8fb4e7120", "0044-03-15 12:00:00.5+00 BC"},
        {oid::timestamp, "ff1af9e8fb4e7120", "0044-03-15 12:00:00.5 BC"},
        {oid::timestamptz, "ff1fe2ffc59c5fff", "0001-12-31 23:59:59.999999+00 BC"},
        {oid::timestamp, "ff1fe2ffc59c6000", "0001-01-01 00:00:00"},
        {oid::timestamp, "7fffffffffffffff", "infinity"},
        {oid::timestamp, "8000000000000000", "-infinity"},
        {oid::timestamptz, "7fffffffffffffff", "infinity"},
        {oid::timestamptz, "8000000000000000", "-infinity"},
        {oid::date, "002c95d3", "9999-12-31"},
        {oid::date, "7fda970c", "5874897-12-31"},
        {oid::date, "fff49d7b", "0044-03-15 BC"},
        {oid::date, "ffda97a7", "4714-11-24 BC"},
        {oid::date, "7fffffff", "infinity"},
        {oid::date, "80000000", "-infinity"},
        {oid::interval, "7fffffffffffffff7fffffff7fffffff", "infinity"},
        {oid::interval, "80000000000000008000000080000000", "-infinity"},
        {oid::timestamptz_array,
         "0000000100000001000004a00000000500000001000000080380e6f773642000000000087fffffffffffffff000000088000000000000000ffffffff"
         "000000080000000000000000",
         "{\"9999-12-31 00:00:00+00\",infinity,-infinity,NULL,\"2000-01-01 00:00:00+00\"}"},
        {oid::timestamptz_array, "0000000100000000000004a0000000010000000100000008fd0f7cc1411fa000", "{\"4714-11-24 00:00:00+00 BC\"}"},
    };

    std::vector<std::string> names;
    std::vector<std::string> values;
    for (std::size_t i = 0; i < std::size(cells); ++i) {
        names.emplace_back("c" + std::to_string(i));
        const auto bytes = hex_to_bytes(cells[i].hex);
        values.emplace_back(bytes.begin(), bytes.end());
    }
    PopulatedResult pr(std::move(names), {std::move(values)});
    for (std::size_t i = 0; i < std::size(cells); ++i) {
        pr.impl.row_description()[i].type_oid    = cells[i].type;
        pr.impl.row_description()[i].format_code = protocol_data_format::Binary;
    }
    const auto result = pr.rs().json();
    for (std::size_t i = 0; i < std::size(cells); ++i)
        EXPECT_EQ(result[0]["c" + std::to_string(i)], cells[i].text) << cells[i].hex;
}

TEST(ResultsetPopulated, JsonTimeZoneOffsets) {
    struct Cell {
        oid         type;
        const char *hex;
        const char *expected;
    };
    const Cell cells[] = {
        {oid::timetz, "0000000c2a0b6f40ffffe3e0", "14:30:45+02"},
        {oid::timetz, "0000000c2a131060ffffe3e0", "14:30:45.5+02"},
        {oid::timetz, "0000000c2a0b6f4000003138", "14:30:45-03:30"},
        {oid::timetz, "0000000c2a0b6f4000000000", "14:30:45+00"},
        {oid::timetz, "0000000c2a0d5180ffffb299", "14:30:45.123456+05:30:15"},
        {oid::timetz, "0000000c2a0b6f4000000001", "14:30:45-00:00:01"},
        {oid::timetz, "000000141dd760000000e0c4", "24:00:00-15:59"},
        {oid::timetz, "0000000000000000ffff1f01", "00:00:00+15:59:59"},
        {oid::timetz_array, "0000000100000001000004f200000003000000010000000c0000000c2a0b6f40ffffe3e0ffffffff0000000c0000000c2a0b6f4000000001",
         "{14:30:45+02,NULL,14:30:45-00:00:01}"},
    };
    for (const auto &cell : cells) {
        SCOPED_TRACE(cell.expected);
        const auto      bytes = qb::pg::test::hex_to_bytes(cell.hex);
        PopulatedResult pr({"value"}, {{std::string(bytes.begin(), bytes.end())}});
        auto           &field = pr.impl.row_description()[0];
        field.type_oid        = cell.type;
        field.format_code     = protocol_data_format::Binary;
        EXPECT_NO_THROW(EXPECT_EQ(pr.rs().json()[0]["value"], cell.expected));
    }
}

TEST(ResultsetPopulated, JsonSerializationPreservesEmptyTextAndRejectsUnknownBinaryOid) {
    PopulatedResult pr({"empty", "null", "unknown"}, {{"", "", "raw"}}, {false, true, false});
    auto           &desc = pr.impl.row_description();
    desc[2].type_oid     = static_cast<oid>(999999);
    desc[2].format_code  = protocol_data_format::Binary;
    resultset rs         = pr.rs();

    EXPECT_EQ(rs[0][0].as<std::string>(), "");
    EXPECT_TRUE(rs[0][1].is_null());
    EXPECT_THROW(rs.json(), error::client_error);

    desc[2].format_code = protocol_data_format::Text;
    const auto result   = rs.json();
    EXPECT_EQ(result[0]["empty"], "");
    EXPECT_TRUE(result[0]["null"].is_null());
    EXPECT_EQ(result[0]["unknown"], "raw");
}

TEST(ResultsetPopulated, JsonIntervals) {
    const auto check = [](const qb::calendar_interval &iv, const char *expected) {
        std::vector<byte> wire;
        TypeConverter<qb::calendar_interval>::to_binary(iv, wire);
        PopulatedResult pr({"iv"}, {{std::string(wire.begin() + sizeof(integer), wire.end())}});
        auto           &field = pr.impl.row_description()[0];
        field.type_oid        = oid::interval;
        field.format_code     = protocol_data_format::Binary;
        EXPECT_EQ(pr.rs().json()[0]["iv"], expected) << expected;
    };
    using std::chrono::microseconds;
    for (const auto &row : qb::pg::test::interval_texts)
        check({row.months, row.days, microseconds{row.micros}}, row.postgres);
    check({0, 0, microseconds::min()}, "-2562047788:00:54.775808");
    check({INT32_MIN, INT32_MIN, microseconds{1}}, "-178956970 years -8 mons -2147483648 days +00:00:00.000001");
    check({0, -1, microseconds{1000000}}, "-1 days +00:00:01");
    EXPECT_EQ(TypeConverter<qb::calendar_interval>::to_text({0, 1, microseconds{}}), "1 day 00:00:00");

    const auto bytes = qb::pg::test::hex_to_bytes(
        "0000000100000001000004a200000003000000010000001000000000000000000000000100000000000000100000000218711a000000000000000000ffffffff");
    PopulatedResult pr({"iv"}, {{std::string(bytes.begin(), bytes.end())}});
    pr.impl.row_description()[0].type_oid    = oid::interval_array;
    pr.impl.row_description()[0].format_code = protocol_data_format::Binary;
    EXPECT_EQ(pr.rs().json()[0]["iv"], R"({"1 day",02:30:00,NULL})");
}

TEST(ResultsetPopulated, JsonSerializationPreservesJsonbWireTextAndArrayLowerBound) {
    auto array_text = [](std::string_view hex) {
        const auto bytes = qb::pg::test::hex_to_bytes(hex);
        return std::string(bytes.begin(), bytes.end());
    };
    // PostgreSQL jsonb_send is version 1 followed by its canonical JSON text.
    // Parsing and dumping this text would change pair arrays and large decimals.
    PopulatedResult pr({"pairs", "nested", "decimal", "zero_bound", "negative_bound"},
                       {{std::string("\x01", 1) + "[[1,2]]", std::string("\x01", 1) + "{\"a\": [[1,2]]}",
                         std::string("\x01", 1) + "12345678901234567890.123456789",
                         array_text("0000000100000000000000170000000300000000000000040000000100000004000000020000000400000003"),
                         array_text("00000001000000000000001700000003fffffffe000000040000000100000004000000020000000400000003")}});
    auto           &desc = pr.impl.row_description();
    for (std::size_t i = 0; i < 3; ++i) {
        desc[i].type_oid    = oid::jsonb;
        desc[i].format_code = protocol_data_format::Binary;
    }
    for (std::size_t i = 3; i < 5; ++i) {
        desc[i].type_oid    = oid::int4_array;
        desc[i].format_code = protocol_data_format::Binary;
    }

    const auto j = pr.rs().json();
    EXPECT_EQ(j[0]["pairs"], "[[1,2]]");
    EXPECT_EQ(j[0]["nested"], "{\"a\": [[1,2]]}");
    EXPECT_EQ(j[0]["decimal"], "12345678901234567890.123456789");
    EXPECT_EQ(j[0]["zero_bound"], "[0:2]={1,2,3}");
    EXPECT_EQ(j[0]["negative_bound"], "[-2:0]={1,2,3}");
}

TEST(ResultsetPopulated, JsonSerializationExtendedArrayEmptyAndNull) {
    const std::pair<oid, const char *> cases[] = {
        {oid::uuid_array, "000000000000000000000b86"},
        {oid::timestamptz_array, "0000000000000000000004a0"},
        {oid::numeric_array, "0000000000000000000006a4"},
        {oid::json_array, "000000000000000000000072"},
        {oid::jsonb_array, "000000000000000000000eda"}
    };
    for (const auto &[type, hex] : cases) {
        SCOPED_TRACE(static_cast<int>(type));
        const auto      bytes = qb::pg::test::hex_to_bytes(hex);
        PopulatedResult pr({"empty", "null"}, {{std::string(bytes.begin(), bytes.end()), ""}}, {false, true});
        for (auto &field : pr.impl.row_description()) {
            field.type_oid    = type;
            field.format_code = protocol_data_format::Binary;
        }
        EXPECT_NO_THROW({
            const auto projection = pr.rs().json();
            EXPECT_EQ(projection[0]["empty"], "{}");
            EXPECT_TRUE(projection[0]["null"].is_null());
        });
    }
}

TEST(ResultsetPopulated, JsonSerializationJsonArraysKeepExactElementText) {
    // These element bytes deliberately cannot round-trip through nlohmann's
    // numeric DOM. Projection is text, not typed JSON decoding: keep every
    // decimal digit, whitespace byte and pair-array shape in the wire payload.
    const std::vector<std::optional<std::string>> elements{
        "12345678901234567890.123456789", R"({"a": [[1,2], 3], "s": "a,b \"x\" \\y"})", "null", std::nullopt, R"("NULL")", "[]"
    };
    const std::string expected =
        R"([-2:3]={12345678901234567890.123456789,"{\"a\": [[1,2], 3], \"s\": \"a,b \\\"x\\\" \\\\y\"}","null",NULL,"\"NULL\"",[]})";
    for (bool jsonb : {false, true}) {
        SCOPED_TRACE(jsonb ? "jsonb[]" : "json[]");
        auto bytes =
            qb::pg::test::hex_to_bytes(jsonb ? "000000010000000100000eda00000006fffffffe" : "00000001000000010000007200000006fffffffe");
        std::string wire(bytes.begin(), bytes.end());
        auto        length = [&](std::uint32_t n) {
            for (unsigned shift : {24u, 16u, 8u, 0u})
                wire.push_back(static_cast<char>((n >> shift) & 0xffu));
        };
        for (const auto &element : elements) {
            if (!element) {
                length(0xffffffffu);
                continue;
            }
            length(static_cast<std::uint32_t>(element->size() + (jsonb ? 1u : 0u)));
            if (jsonb)
                wire.push_back('\x01');
            wire += *element;
        }
        EXPECT_NO_THROW({
            qb::json projection;
            {
                PopulatedResult pr({"array"}, {{wire}});
                auto           &field = pr.impl.row_description()[0];
                field.type_oid        = jsonb ? oid::jsonb_array : oid::json_array;
                field.format_code     = protocol_data_format::Binary;
                projection            = pr.rs().json();
            } // A projected string must outlive all borrowed field storage.
            ASSERT_TRUE(projection[0]["array"].is_string());
            EXPECT_EQ(projection[0]["array"].get<std::string>(), expected);
        });
    }
}

// array_send bytes. Each dimension has a length and a lower bound.
static std::string
array_wire(std::uint32_t element_oid, std::initializer_list<std::pair<std::int32_t, std::int32_t>> dimensions,
           const std::vector<std::optional<std::string>> &elements) {
    std::string wire;
    const auto  put = [&wire](std::uint32_t value) {
        for (unsigned shift : {24u, 16u, 8u, 0u})
            wire.push_back(static_cast<char>((value >> shift) & 0xffu));
    };
    put(static_cast<std::uint32_t>(dimensions.size()));
    put(1);
    put(element_oid);
    for (auto [length, lower] : dimensions) {
        put(static_cast<std::uint32_t>(length));
        put(static_cast<std::uint32_t>(lower));
    }
    for (const auto &element : elements) {
        if (!element) {
            put(0xffffffffu);
            continue;
        }
        put(static_cast<std::uint32_t>(element->size()));
        wire += *element;
    }
    return wire;
}

static std::string
array_wire(std::uint32_t element_oid, std::int32_t lower, const std::vector<std::optional<std::string>> &elements) {
    return array_wire(element_oid, {{static_cast<std::int32_t>(elements.size()), lower}}, elements);
}

static std::string
project(oid type, const std::string &wire) {
    PopulatedResult pr({"a"}, {{wire}});
    pr.impl.row_description()[0].type_oid    = type;
    pr.impl.row_description()[0].format_code = protocol_data_format::Binary;
    return pr.rs().json()[0]["a"].get<std::string>();
}

static std::string
wire_bytes(std::string_view hex) {
    const auto data = qb::pg::test::hex_to_bytes(hex);
    return std::string(data.begin(), data.end());
}

TEST(ResultsetPopulated, JsonArrayElementQuoting) {
    // PostgreSQL 18.7 array_out. Feed the text from json_send or jsonb_send:
    // json keeps the input spelling, jsonb has already normalized it.
    for (bool jsonb : {false, true}) {
        SCOPED_TRACE(jsonb ? "jsonb[]" : "json[]");
        const auto id    = static_cast<std::uint32_t>(jsonb ? oid::jsonb : oid::json);
        const auto check = [&](std::vector<std::optional<std::string>> elements, const char *expected,
                               std::initializer_list<std::pair<std::int32_t, std::int32_t>> dimensions = {}) {
            if (jsonb) {
                for (auto &element : elements)
                    if (element)
                        element->insert(0, 1, '\x01');
            }
            const auto wire = dimensions.size() || elements.empty() ? array_wire(id, dimensions, elements) : array_wire(id, 1, elements);
            EXPECT_EQ(project(jsonb ? oid::jsonb_array : oid::json_array, wire), expected);
        };

        check({"1"}, "{1}");
        check({"1.5", "-2", jsonb ? "1000" : "1e3"}, jsonb ? "{1.5,-2,1000}" : "{1.5,-2,1e3}");
        check({"true", "false"}, "{true,false}");
        check({"null"}, R"({"null"})");
        check({std::nullopt}, "{NULL}");
        check({"null", std::nullopt, "1"}, R"({"null",NULL,1})");
        check({R"("a")"}, R"({"\"a\""})");
        check({R"("")"}, R"({"\"\""})");
        check({"[1]"}, "{[1]}");
        check({jsonb ? "[1, 2]" : "[1,2]"}, jsonb ? R"({"[1, 2]"})" : R"({"[1,2]"})");
        check({"[1, 2]"}, R"({"[1, 2]"})");
        check({"{}"}, R"({"{}"})");
        check({jsonb ? R"({"a": 1})" : R"({"a":1})"}, jsonb ? R"({"{\"a\": 1}"})" : R"({"{\"a\":1}"})");
        check({R"({"a": 1})"}, R"({"{\"a\": 1}"})");
        check({jsonb ? "1" : " 1 "}, jsonb ? "{1}" : R"({" 1 "})");
        check({R"("a b")"}, R"({"\"a b\""})");
        check({R"("NULL")"}, R"({"\"NULL\""})");
        check({R"("null")"}, R"({"\"null\""})");
        check({R"("a\\b")"}, R"({"\"a\\\\b\""})");
        check({R"("a\"b")"}, R"({"\"a\\\"b\""})");
        check({R"("é")"}, R"({"\"é\""})");
        check({}, "{}");
        check({"1", "true", "null", std::nullopt}, R"({{1,true},{"null",NULL}})", {{2, 1}, {2, 1}});
        check({"1", R"("a")"}, R"([0:1]={1,"\"a\""})", {{2, 0}});
        check({"1", R"("x")", "[1]", "null"}, R"([2:3][0:1]={{1,"\"x\""},{[1],"null"}})", {{2, 2}, {2, 0}});
        check({"1", "2", "3", "4", "5", "6", "7", "null"}, R"({{{1,2},{3,4}},{{5,6},{7,"null"}}})", {{2, 1}, {2, 1}, {2, 1}});
        check({"0"}, "{0}");
        check({jsonb ? "0.0" : "-0.0"}, jsonb ? "{0.0}" : "{-0.0}");
        check({"123456789012345678901234567890"}, "{123456789012345678901234567890}");
        check({"[]"}, "{[]}");
        check({jsonb ? "[[1], [2]]" : "[[1],[2]]"}, jsonb ? R"({"[[1], [2]]"})" : R"({"[[1],[2]]"})");
        check({jsonb ? R"(["a", "b"])" : R"(["a","b"])"}, jsonb ? R"({"[\"a\", \"b\"]"})" : R"({"[\"a\",\"b\"]"})");

        // Mix bare, quoted and missing elements across dimension boundaries.
        const auto object = R"({"a": 1})";
        check({"1", object, "[1, 2]", "null"}, R"({{1,"{\"a\": 1}"},{"[1, 2]","null"}})", {{2, 1}, {2, 1}});
        check({"1", std::nullopt, std::nullopt, "null"}, R"({{1,NULL},{NULL,"null"}})", {{2, 1}, {2, 1}});
        check({"1", object}, R"([0:1]={1,"{\"a\": 1}"})", {{2, 0}});
        check({"1", object, "[1, 2]", "null"}, R"([2:3][0:1]={{1,"{\"a\": 1}"},{"[1, 2]","null"}})", {{2, 2}, {2, 0}});
        check({"1", object, "[1, 2]", "null", "null", "[1, 2]", object, "1"},
              R"({{{1,"{\"a\": 1}"},{"[1, 2]","null"}},{{"null","[1, 2]"},{"{\"a\": 1}",1}}})", {{2, 1}, {2, 1}, {2, 1}});
        check({"1", std::nullopt, object}, R"({1,NULL,"{\"a\": 1}"})");
    }
}

TEST(ResultsetPopulated, JsonArrayErrorMessages) {
    const auto rejects = [](oid type, const std::string &wire, const char *message) {
        try {
            (void) project(type, wire);
            FAIL() << "Expected " << message;
        } catch (std::exception const &e) {
            EXPECT_STREQ(e.what(), message);
        }
    };
    for (const auto &payload : {"", "\x01", "\x02null"})
        rejects(oid::jsonb_array, array_wire(3802, 1, {payload}), "results::json(): unsupported JSONB array element version or empty payload");
    rejects(oid::json_array, array_wire(114, 1, {""}), "results::json(): empty JSON array element payload");
    for (const auto type : {oid::json_array, oid::jsonb_array}) {
        const auto id = type == oid::json_array ? 114u : 3802u;
        rejects(type, wire_bytes("00000001"), "results::json(): invalid binary array header");
        rejects(type, array_wire(id, {{1, 1}}, {}) + wire_bytes("0000000501"), "results::json(): invalid binary array element length");
    }
}

TEST(ResultsetPopulated, JsonFloatText) {
    // The shortest decimal is a tie in both the binary cell and the array element.
    EXPECT_EQ(project(oid::float8, wire_bytes("44b52d02c7e14af6")), "9.999999999999999e+22");
    EXPECT_EQ(project(oid::float4_array, array_wire(700, 1, {wire_bytes("50df8476")})), "{3.0000001e+10}");

    const auto f = wire_bytes("47c35000");
    const auto d = wire_bytes("3f1a36e2eb1c432d");
    EXPECT_EQ(project(oid::float4, f), "100000");
    EXPECT_EQ(project(oid::float8, d), "0.0001");
    EXPECT_EQ(project(oid::float4, wire_bytes("4996b438")), "1.234567e+06");
    EXPECT_EQ(project(oid::float8, wire_bytes("437b69b4ba630f35")), "1.2345678901234568e+17");
    EXPECT_EQ(project(oid::float4_array, array_wire(700, 1,
                                                    {f, wire_bytes("38d1b717"), std::nullopt, wire_bytes("7fc00000"), wire_bytes("ff800000"),
                                                     wire_bytes("4996b438")})),
              "{100000,0.0001,NULL,NaN,-Infinity,1.234567e+06}");
    EXPECT_EQ(project(oid::float8_array,
                      array_wire(701, 1,
                                 {wire_bytes("40f86a0000000000"), d, std::nullopt, wire_bytes("7ff8000000000000"),
                                  wire_bytes("7ff0000000000000"), wire_bytes("8000000000000000"), wire_bytes("430c6bf526340000")})),
              "{100000,0.0001,NULL,NaN,Infinity,-0,1e+15}");
    EXPECT_EQ(project(oid::float8_array, array_wire(701, {{1, 1}, {2, 0}}, {d, wire_bytes("430c6bf526340000")})),
              "[1:1][0:1]={{0.0001,1e+15}}");
}

TEST(ResultsetPopulated, JsonArrayDimensions) {
    // One present value per element codec. Include array quoting in the expected spelling.
    const struct {
        oid         type;
        const char *hex;
        const char *text;
    } cases[] = {
        {oid::boolean, "01", "t"},
        {oid::int2, "fffe", "-2"},
        {oid::int4, "00000003", "3"},
        {oid::int8, "7fffffffffffffff", "9223372036854775807"},
        {oid::float4, "3fc00000", "1.5"},
        {oid::float8, "3ff8000000000000", "1.5"},
        {oid::numeric, "000200000000000200011388", "1.50"},
        {oid::uuid, "00000000000000000000000000000001", "00000000-0000-0000-0000-000000000001"},
        {oid::text, "622063", R"("b c")"},
        {oid::varchar, "782279", R"("x\"y")"},
        {oid::timestamptz, "0002cd034c341920", R"("2024-12-24 14:00:00.5+00")"},
        {oid::timestamp, "0002cd034c304890", R"("2024-12-24 14:00:00.25")"},
        {oid::time, "0000000c2a131060", "14:30:45.5"},
        {oid::timetz, "0000000c2a131060ffffb2a8", "14:30:45.5+05:30"},
        {oid::interval, "00000000000000000000000100000000", R"("1 day")"},
        {oid::json, "7b2261223a20317d", R"("{\"a\": 1}")"},
        {oid::jsonb, "015b312c20325d", R"("[1, 2]")"}
    };
    for (const auto &[type, hex, text] : cases) {
        const auto id = static_cast<std::uint32_t>(type);
        SCOPED_TRACE(id);
        const auto        array = array_oid_for_element(type);
        const auto        value = wire_bytes(hex);
        const std::string pair  = std::string("{") + text + ",NULL}";
        EXPECT_EQ(project(array, array_wire(id, {}, {})), "{}");
        EXPECT_EQ(project(array, array_wire(id, 0, {value, std::nullopt})), "[0:1]=" + pair);
        EXPECT_NO_THROW(EXPECT_EQ(project(array, array_wire(id, {{2, 1}, {2, -1}}, {value, std::nullopt, std::nullopt, value})),
                                  "[1:2][-1:0]={" + pair + ",{NULL," + text + "}}"));
        EXPECT_NO_THROW(EXPECT_EQ(project(array, array_wire(id, {{2, 1}, {1, 1}, {2, 1}}, {value, std::nullopt, std::nullopt, value})),
                                  "{{" + pair + "},{{NULL," + text + "}}}"));
    }
    EXPECT_EQ(project(oid::int4_array, array_wire(23, {{1, 1}, {1, 1}, {1, 1}, {1, 1}}, {std::nullopt})), "{{{{NULL}}}}");
    EXPECT_EQ(project(oid::int4_array, array_wire(23, {{1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}}, {std::nullopt})), "{{{{{NULL}}}}}");
    const auto six = array_wire(23, {{1, -2}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {2, 3}}, {wire_bytes("00000001"), std::nullopt});
    EXPECT_EQ(project(oid::int4_array, six), "[-2:-2][1:1][1:1][1:1][1:1][3:4]={{{{{{1,NULL}}}}}}");

    // Dimensions of unequal lengths: a brace closes where its own dimension ends, and the values keep the row order.
    std::vector<std::optional<std::string>> twelve;
    for (char value = 1; value <= 12; ++value)
        twelve.emplace_back(std::string{'\0', '\0', '\0', value});
    EXPECT_EQ(project(oid::int4_array, array_wire(23, {{3, 1}, {4, 1}}, twelve)), "{{1,2,3,4},{5,6,7,8},{9,10,11,12}}");
    EXPECT_EQ(project(oid::int4_array, array_wire(23, {{2, 1}, {3, 1}, {2, 1}}, twelve)), "{{{1,2},{3,4},{5,6}},{{7,8},{9,10},{11,12}}}");
    EXPECT_EQ(project(oid::int4_array, array_wire(23, {{4, 1}, {1, 1}, {3, 1}}, twelve)), "{{{1,2,3}},{{4,5,6}},{{7,8,9}},{{10,11,12}}}");
    EXPECT_EQ(project(oid::int4_array, array_wire(23, {{2, 0}, {1, 1}, {2, 1}, {3, 1}}, twelve)),
              "[0:1][1:1][1:2][1:3]={{{{1,2,3},{4,5,6}}},{{{7,8,9},{10,11,12}}}}");
}

TEST(ResultsetPopulated, JsonArrayFraming) {
    const auto valid = array_wire(23, {{1, 1}, {2, 1}}, {wire_bytes("00000001"), std::nullopt});
    for (std::size_t n = 0; n < valid.size(); ++n)
        EXPECT_THROW((void) project(oid::int4_array, valid.substr(0, n)), error::client_error) << n;
    for (const auto &bad :
         {wire_bytes("ffffffff0000000000000017"), array_wire(23, {{1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}}, {std::nullopt}),
          array_wire(23, {{0, 1}, {2, 1}}, {}), array_wire(23, {{-1, 1}}, {}), array_wire(23, {{2, 1}, {2, 1}}, {std::nullopt, std::nullopt}),
          array_wire(23, {{INT32_MAX, 1}, {INT32_MAX, 1}}, {std::nullopt}),
          array_wire(23, {{1, 1}, {2, INT32_MAX}}, {std::nullopt, std::nullopt}), array_wire(23, {}, {}) + "x", valid + "x",
          array_wire(23, {{1, 1}}, {}) + wire_bytes("fffffffe"), array_wire(23, {{1, 1}}, {}) + wire_bytes("7fffffff01")})
        EXPECT_THROW((void) project(oid::int4_array, bad), error::client_error);
}

TEST(ResultsetPopulated, JsonTextArrays) {
    const std::pair<const char *, const char *> elements[] = {
        {"a", "{a}"},           {"b c", "{\"b c\"}"},   {"", "{\"\"}"},           {"NULL", "{\"NULL\"}"},
        {"null", "{\"null\"}"}, {"Null", "{\"Null\"}"}, {"nul", "{nul}"},         {"a,b", "{\"a,b\"}"},
        {"a{b", "{\"a{b\"}"},   {"a}b", "{\"a}b\"}"},   {"a\"b", "{\"a\\\"b\"}"}, {"a\\b", "{\"a\\\\b\"}"},
        {" a", "{\" a\"}"},     {"a ", "{\"a \"}"},     {"a\tb", "{\"a\tb\"}"},   {"a\nb", "{\"a\nb\"}"},
        {"é", "{é}"},           {"a;b", "{a;b}"},       {"a'b", "{a'b}"},         {"{}", "{\"{}\"}"},
        {"_", "{_}"},           {"nULl", "{\"nULl\"}"}, {"NULLx", "{NULLx}"},     {"\r", "{\"\r\"}"},
        {"\f", "{\"\f\"}"},     {"\v", "{\"\v\"}"},
    };
    const auto bytes = [](const char *hex) {
        const auto data = qb::pg::test::hex_to_bytes(hex);
        return std::string(data.begin(), data.end());
    };
    EXPECT_NO_THROW(EXPECT_EQ(project(oid::text_array, bytes("000000000000000000000019")), "{}"));
    EXPECT_NO_THROW(EXPECT_EQ(
        project(oid::text_array, bytes("000000020000000000000019000000020000000100000002000000010000000161000000016200000001630000000164")),
        "{{a,b},{c,d}}"));
    EXPECT_NO_THROW(EXPECT_EQ(
        project(oid::text_array, bytes("000000020000000100000019000000020000000000000002ffffffff0000000161ffffffff000000036220630000000164")),
        "[0:1][-1:0]={{a,NULL},{\"b c\",d}}"));
    for (const auto *hex :
         {"00000002", "000000070000000000000019", "000000010000000000000019000000027fffffff",
          "0000000200000000000000197fffffff000000017fffffff00000001", "0000000100000000000000190000000100000001fffffffe",
          "00000001000000000000001900000001000000010000000261", "0000000100000000000000190000000100000001ffffffff00"})
        EXPECT_THROW((void) project(oid::text_array, bytes(hex)), error::client_error) << hex;
    EXPECT_THROW((void) project(oid::text_array, array_wire(25, INT32_MAX, {"a", "b"})), error::client_error);
    EXPECT_EQ(project(oid::text_array, array_wire(25, 1, {})), "{}");
    for (auto type : {oid::text_array, oid::varchar_array}) {
        SCOPED_TRACE(static_cast<int>(type));
        const auto id = type == oid::text_array ? 25u : 1043u;
        for (const auto &[element, expected] : elements)
            EXPECT_EQ(project(type, array_wire(id, 1, {element})), expected) << element;
        EXPECT_EQ(project(type, array_wire(id, 1, {"a", "b c", std::nullopt, ""})), R"({a,"b c",NULL,""})");
        EXPECT_EQ(project(type, array_wire(id, 0, {"a", "b"})), "[0:1]={a,b}");
    }
    EXPECT_EQ(TypeConverter<std::vector<std::string>>::to_text({"a", "b"}), R"({"a","b"})");
}

// json() writes a binary array's literal in place (Huly QB-1087): no typed vector, no string per
// element, the bounds first. Check each element as PostgreSQL writes it, including NULL
// elements, lower bounds, the quoting and escaping of TEXT, UUID case, the timestamp formatter on
// both sides of 1970 and the fractional seconds, every NUMERIC scale and special value as a live
// server wrote it (gt::numeric), and the integer and float extremes.
TEST(ResultsetPopulated, JsonSerializationBinaryArraysKeepEverySpelling) {
    using qb::pg::test::hex_to_bytes;
    const auto bytes = [](const char *hex) {
        const auto b = hex_to_bytes(hex);
        return std::optional<std::string>(std::string(b.begin(), b.end()));
    };
    struct Case {
        const char *name;
        oid         type;
        std::string wire;
        std::string text;
    };
    std::vector<Case> cases;

    std::vector<std::optional<std::string>> numerics;
    std::string                             numeric_text;
    const auto                              add_numeric = [&](const qb::pg::test::gt::numeric::Case &golden) {
        numerics.push_back(bytes(golden.hex));
        numeric_text += std::string(numeric_text.empty() ? "" : ",") + golden.expect;
    };
    for (const auto &golden : qb::pg::test::gt::numeric::finite)
        add_numeric(golden);
    numerics.emplace_back(std::nullopt);
    numeric_text += ",NULL";
    for (const auto &golden : qb::pg::test::gt::numeric::specials)
        add_numeric(golden);
    cases.push_back(
        {"numeric", oid::numeric_array, array_wire(1700, -3, numerics),
         "[-3:" + std::to_string(-3 + static_cast<int>(numerics.size()) - 1) + "]={" + numeric_text + "}"});

    cases.push_back(
        {"uuid", oid::uuid_array,
         array_wire(2950, 1,
                    {bytes("00000000000000000000000000000000"), bytes("ffffffffffffffffffffffffffffffff"), std::nullopt,
                     bytes("550e8400e29b41d4a716446655440000"), bytes("0123456789abcdef0123456789abcdef")}),
         "{00000000-0000-0000-0000-000000000000,ffffffff-ffff-ffff-ffff-ffffffffffff,NULL,"
         "550e8400-e29b-41d4-a716-446655440000,01234567-89ab-cdef-0123-456789abcdef}"});

    cases.push_back(
        {"timestamptz", oid::timestamptz_array,
         array_wire(1184, 0,
                    {bytes("ffde5dcb74228000"), bytes("fffca2fec4b8ddc1"), std::nullopt, bytes("ffffffffffffffff"), bytes("0000000000000000"),
                     bytes(qb::pg::test::gt::temporal::ts_2024_03_15), bytes("001688e5b1d43fff")}),
         R"([0:6]={"1700-01-01 00:00:00+00","1969-12-31 23:59:59.000001+00",NULL,"1999-12-31 23:59:59.999999+00",)"
         R"("2000-01-01 00:00:00+00","2024-03-15 14:30:45.123456+00","2200-12-31 23:59:59.999999+00"})"});

    const std::string long_plain(64, 'q');
    const std::string many_quotes(20, '"');
    std::string       many_quotes_text = "\"";
    for (std::size_t i = 0; i < many_quotes.size(); ++i)
        many_quotes_text += "\\\"";
    many_quotes_text += '"';
    cases.push_back(
        {"text", oid::text_array,
         array_wire(25, 1,
                    {std::string(), std::string("\""), std::string("\\"), std::string("NULL"), std::nullopt, std::string("a,b"),
                     std::string("{x}"), std::string("  sp  "), long_plain, many_quotes, std::string(R"(mixed "q" and \b\)")}),
         R"({"","\"","\\","NULL",NULL,"a,b","{x}","  sp  ",)" + long_plain + "," + many_quotes_text + R"(,"mixed \"q\" and \\b\\"})"});

    cases.push_back(
        {"int8", oid::int8_array, array_wire(20, 1, {bytes("8000000000000000"), bytes("0000000000000000"), bytes("7fffffffffffffff")}),
         "{-9223372036854775808,0,9223372036854775807}"});

    cases.push_back(
        {"float8", oid::float8_array,
         array_wire(701, 1,
                    {bytes("7ff8000000000000"), bytes("7ff0000000000000"), bytes("fff0000000000000"), std::nullopt, bytes("3ff8000000000000")}),
         "{NaN,Infinity,-Infinity,NULL,1.5}"});

    std::vector<std::string> names;
    std::vector<std::string> values;
    for (const Case &c : cases) {
        names.emplace_back(c.name);
        values.push_back(c.wire);
    }
    PopulatedResult pr(std::move(names), {std::move(values)});
    for (std::size_t i = 0; i < cases.size(); ++i) {
        pr.impl.row_description()[i].type_oid    = cases[i].type;
        pr.impl.row_description()[i].format_code = protocol_data_format::Binary;
    }
    const auto result = pr.rs().json();
    for (const Case &c : cases)
        EXPECT_EQ(result[0][c.name], c.text) << c.name;
}

TEST(ResultsetPopulated, JsonSerializationRejectsInvalidJsonbVersionAndArrayBoundOverflow) {
    PopulatedResult bad_version({"doc"}, {{std::string("\x02", 1) + "[[1,2]]"}});
    bad_version.impl.row_description()[0].type_oid    = oid::jsonb;
    bad_version.impl.row_description()[0].format_code = protocol_data_format::Binary;
    EXPECT_THROW(bad_version.rs().json(), error::client_error);

    const auto bytes = qb::pg::test::hex_to_bytes("000000010000000000000017000000037fffffff000000040000000100000004000000020000000400000003");
    PopulatedResult overflow({"arr"}, {{std::string(bytes.begin(), bytes.end())}});
    overflow.impl.row_description()[0].type_oid    = oid::int4_array;
    overflow.impl.row_description()[0].format_code = protocol_data_format::Binary;
    EXPECT_THROW(overflow.rs().json(), error::client_error);

    const auto      multidim = qb::pg::test::hex_to_bytes(qb::pg::test::gt::array::int4_2d_2x3);
    PopulatedResult two_dims({"arr"}, {{std::string(multidim.begin(), multidim.end())}});
    two_dims.impl.row_description()[0].type_oid    = oid::int4_array;
    two_dims.impl.row_description()[0].format_code = protocol_data_format::Binary;
    EXPECT_EQ(two_dims.rs().json()[0]["arr"], "{{1,2,3},{4,5,6}}");
    EXPECT_THROW((void) two_dims.rs()[0][0].as<std::vector<integer>>(), error::field_type_mismatch);

    const std::pair<oid, const char *> malformed_arrays[] = {
        // JSONB version 2, version 1 without JSON text, and a zero-length element.
        {oid::jsonb_array, "000000010000000000000eda000000010000000100000005026e756c6c"},
        {oid::jsonb_array, "000000010000000000000eda00000001000000010000000101"},
        {oid::jsonb_array, "000000010000000000000eda000000010000000100000000"},
        // Truncated element, illegal negative length, and overflowing upper bound.
        {oid::jsonb_array, "000000010000000000000eda00000001000000010000000501"},
        {oid::jsonb_array, "000000010000000000000eda0000000100000001fffffffe"},
        {oid::jsonb_array, "000000010000000100000eda000000027fffffffffffffffffffffff"},
        // A non-1 bound on an empty one-dimensional array is not representable.
        {oid::jsonb_array, "000000010000000000000eda0000000000000000"},
        // JSON has no version byte, but a present empty payload is not a JSON value.
        {oid::json_array, "000000010000000000000072000000010000000100000000"},
        {oid::json_array, "00000001"}
    };
    for (const auto &[type, hex] : malformed_arrays) {
        SCOPED_TRACE(hex);
        const auto      malformed = qb::pg::test::hex_to_bytes(hex);
        PopulatedResult pr({"array"}, {{std::string(malformed.begin(), malformed.end())}});
        pr.impl.row_description()[0].type_oid    = type;
        pr.impl.row_description()[0].format_code = protocol_data_format::Binary;
        EXPECT_THROW(pr.rs().json(), error::client_error);
    }
    for (oid type : {oid::json_array, oid::jsonb_array}) {
        const auto id = type == oid::json_array ? 114u : 3802u;
        EXPECT_THROW((void) project(type, array_wire(id, {{1, 1}, {1, 1}}, {""})), error::client_error);
    }
}

// ----------------------------------------------------------------------------
// resultset move semantics / dtor (regression for the P0-17 memory leak)
// ----------------------------------------------------------------------------

TEST(ResultsetDataStructure, MoveSemanticsAndDtor) {
    // Create+destroy many resultsets — ASan/valgrind catch a leak here.
    {
        std::vector<qb::pg::resultset> resultsets;
        resultsets.reserve(100);
        for (int i = 0; i < 100; ++i) {
            qb::pg::resultset rs;
            resultsets.push_back(std::move(rs));
        }
    }

    // Move-construct: the moved-to object is usable, the moved-from does not crash.
    {
        qb::pg::resultset original;
        qb::pg::resultset moved(std::move(original));
        EXPECT_NO_THROW({ (void) moved.empty(); });
    }

    // Move-assign: ownership transfers cleanly.
    {
        qb::pg::resultset rs1;
        qb::pg::resultset rs2;
        rs2 = std::move(rs1);
        EXPECT_NO_THROW({ (void) rs2.empty(); });
    }
}

// An empty resultset reports zero columns and is empty (honest name — the legacy
// "OutOfRangeThrows" never triggered the throw it claimed, so it is dropped in favor
// of the invariants that are actually observable without a live connection).
TEST(ResultsetDataStructure, EmptyInvariants) {
    qb::pg::resultset rs;
    EXPECT_EQ(rs.columns_size(), 0u);
    EXPECT_TRUE(rs.empty());
    EXPECT_EQ(rs.size(), 0u);
}

// ----------------------------------------------------------------------------
// row_data::null_map (vector<bool> bitmap — P0-4)
// ----------------------------------------------------------------------------

TEST(NullBitmapDataStructure, VectorBoolBitmap) {
    row_data row;
    row.null_map.resize(5, false); // 5 columns, all non-NULL initially
    row.null_map[1] = true;        // column 1 is NULL
    row.null_map[3] = true;        // column 3 is NULL

    EXPECT_FALSE(row.null_map[0]);
    EXPECT_TRUE(row.null_map[1]);
    EXPECT_FALSE(row.null_map[2]);
    EXPECT_TRUE(row.null_map[3]);
    EXPECT_FALSE(row.null_map[4]);
    EXPECT_EQ(row.null_map.size(), 5u);
}

// ----------------------------------------------------------------------------
// ParamSerializer batch buffer (P0-3) — assert the encoded bytes, not just a count
// ----------------------------------------------------------------------------

// A statement's parameters are the serializer's own buffers: given up by an rvalue, they are moved, and an lvalue lends them.
TEST(ParamSerializerBatch, ASerializerGivenUpGivesItsBuffersNotCopies) {
    ParamSerializer serializer;
    serializer.serialize_params(std::string(200, 'x'), 7);
    const auto        bytes = serializer.params_buffer();
    const auto        types = serializer.param_types();
    const void *const data  = serializer.params_buffer().data();
    const void *const oids  = serializer.param_types().data();

    const auto taken       = std::move(serializer).params_buffer();
    const auto taken_types = std::move(serializer).param_types();
    EXPECT_EQ(static_cast<const void *>(taken.data()), data) << "the parameters were copied";
    EXPECT_EQ(static_cast<const void *>(taken_types.data()), oids) << "the types were copied";
    EXPECT_EQ(taken, bytes);
    EXPECT_EQ(taken_types, types);

    // What a statement is made of is the same bytes.
    const qb::pg::detail::QueryParams params(std::string(200, 'x'), 7);
    EXPECT_EQ(params.get(), bytes);
    EXPECT_EQ(params.param_types(), types);
}

TEST(ParamSerializerBatch, StringVectorEncodesExactBytes) {
    ParamSerializer serializer;

    std::vector<std::string> values;
    for (int i = 0; i < 100; ++i)
        values.push_back("test_value_" + std::to_string(i));

    serializer.add_string_vector(values);

    // One param per string.
    EXPECT_EQ(serializer.param_count(), 100);

    // add_string_vector emits, per string, [int32 big-endian length][raw bytes] with
    // no leading count. Compute the exact total and verify it.
    std::size_t expected_bytes = 0;
    for (const auto &v : values)
        expected_bytes += sizeof(integer) + v.size();
    const auto &buffer = serializer.params_buffer();
    EXPECT_EQ(buffer.size(), expected_bytes);

    // reserve() (P0-3) means the capacity is at least the final size — no shrink.
    EXPECT_GE(buffer.capacity(), buffer.size());

    // Decode the first and last param straight out of the buffer to prove the layout.
    auto read_len = [&](std::size_t off) {
        integer be;
        std::memcpy(&be, buffer.data() + off, sizeof(integer));
        return static_cast<integer>(ntohl(be));
    };
    // First param.
    integer first_len = read_len(0);
    ASSERT_EQ(first_len, static_cast<integer>(values.front().size()));
    EXPECT_EQ(std::string(buffer.data() + sizeof(integer), buffer.data() + sizeof(integer) + first_len), values.front());

    // Last param (walk to its offset).
    std::size_t off = 0;
    for (std::size_t i = 0; i + 1 < values.size(); ++i)
        off += sizeof(integer) + values[i].size();
    integer last_len = read_len(off);
    ASSERT_EQ(last_len, static_cast<integer>(values.back().size()));
    EXPECT_EQ(std::string(buffer.data() + off + sizeof(integer), buffer.data() + off + sizeof(integer) + last_len), values.back());
}

// ----------------------------------------------------------------------------
// std::chrono::seconds INTERVAL conversion — assert the decoded VALUE, not size()
// ----------------------------------------------------------------------------

TEST(IntervalConversionDataStructure, ChronoDurationValueRoundTrip) {
    using namespace std::chrono;
    const auto duration = seconds(3600); // 1 hour

    std::vector<byte> buffer;
    TypeConverter<seconds>::to_binary(duration, buffer);
    // to_binary emits [int32 length == 16][int64 micros][int32 days][int32 months].
    ASSERT_EQ(buffer.size(), sizeof(integer) + 16u);
    integer len;
    std::memcpy(&len, buffer.data(), sizeof(integer));
    EXPECT_EQ(ntohl(len), 16);

    // OID is INTERVAL (1186).
    EXPECT_EQ(TypeConverter<seconds>::get_oid(), 1186);

    // The value round-trips through from_binary (strip the 4-byte length prefix).
    std::vector<byte> body(buffer.begin() + sizeof(integer), buffer.end());
    EXPECT_EQ(TypeConverter<seconds>::from_binary(body).count(), 3600);

    // Text spelling.
    EXPECT_EQ(TypeConverter<seconds>::to_text(duration), "3600 seconds");
}

// ----------------------------------------------------------------------------
// connection_options keepalive defaults (P1-1)
// ----------------------------------------------------------------------------

TEST(ConnectionOptionsDataStructure, KeepaliveDefaultsAndMutation) {
    qb::pg::connection_options opts;
    EXPECT_EQ(opts.keepalive_interval, 0); // disabled by default
    EXPECT_EQ(opts.keepalive_probes, 3);
    EXPECT_EQ(opts.keepalive_idle, 60);

    opts.keepalive_interval = 30;
    opts.keepalive_probes   = 5;
    opts.keepalive_idle     = 120;
    EXPECT_EQ(opts.keepalive_interval, 30);
    EXPECT_EQ(opts.keepalive_probes, 5);
    EXPECT_EQ(opts.keepalive_idle, 120);
}

// ----------------------------------------------------------------------------
// Reply<T> / Reply<void> std::expected-style monadic combinators
// ----------------------------------------------------------------------------

TEST(ReplyMonadicDataStructure, TransformAndThenOrElseValueOr) {
    using qb::pg::Reply;
    using qb::pg::error::db_error;

    const auto ok = Reply<int>::success(21);
    EXPECT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 21);
    EXPECT_EQ(ok.value_or(99), 21);
    EXPECT_EQ(ok.transform([](int x) { return x * 2; }).result(), 42);               // int -> int
    EXPECT_EQ(ok.transform([](int x) { return std::to_string(x); }).result(), "21"); // int -> string
    auto chained = ok.and_then([](int x) { return Reply<std::string>::success("v" + std::to_string(x)); });
    EXPECT_TRUE(chained.ok());
    EXPECT_EQ(chained.result(), "v21");

    const auto bad = Reply<int>::failure(db_error{"boom"});
    EXPECT_FALSE(bad.has_value());
    EXPECT_EQ(bad.value_or(7), 7);
    EXPECT_FALSE(bad.transform([](int x) { return x * 2; }).ok()); // f not called, error propagates
    EXPECT_FALSE(bad.and_then([](int) { return Reply<int>::success(1); }).ok());
    auto recovered = bad.or_else([](db_error const &) { return Reply<int>::success(123); });
    EXPECT_TRUE(recovered.ok());
    EXPECT_EQ(recovered.result(), 123);

    // Reply<void>
    EXPECT_TRUE(Reply<void>::success().and_then([] { return Reply<int>::success(5); }).ok());
    EXPECT_FALSE(Reply<void>::failure(db_error{"x"}).and_then([] { return Reply<int>::success(5); }).ok());
    EXPECT_TRUE(Reply<void>::failure(db_error{"x"}).or_else([](db_error const &) { return Reply<void>::success(); }).ok());
}

namespace reply_payload_test {
/// A payload that counts what is made of it without a value: a reply that is given one makes no other.
struct Counted {
    static inline int made = 0;
    int               value{};
    Counted() {
        ++made;
    }
    explicit Counted(int v)
        : value(v) {}
};
} // namespace reply_payload_test

/// success(value) builds its payload once, from the value.
TEST(ReplyMonadicDataStructure, ASuccessBuildsItsPayloadOnceFromTheValue) {
    using reply_payload_test::Counted;
    Counted::made = 0;
    auto reply    = qb::pg::Reply<Counted>::success(Counted{7});
    EXPECT_TRUE(reply.ok());
    EXPECT_EQ(reply.result().value, 7);
    EXPECT_EQ(Counted::made, 0);
}

// Huly QB-1284: a reply that is a temporary gives its payload, it does not lend it. `for (auto const &row : (co_await
// db.execute(sql)).result())` read the rows of a reply that the statement had destroyed. The typed tests below check the return
// types.
TEST(ReplyMonadicDataStructure, ATemporaryReplyGivesItsPayloadByValue) {
    using Names = std::vector<std::string>;
    using R     = qb::pg::Reply<Names>;
    EXPECT_TRUE(noexcept(*std::declval<R>()));

    const Names names{std::string(40, 'a'), std::string(40, 'b')};
    const auto  answered = [&] {
        return R::success(names);
    };
    Names seen;
    for (auto const &name : answered().result()) // as a program writes it over a co_await
        seen.push_back(name);
    EXPECT_EQ(seen, names);
    auto const &kept = *answered();
    EXPECT_EQ(kept, names);

    const auto fixed = answered();
    EXPECT_EQ(std::move(fixed).result(), names);
    EXPECT_EQ(*std::move(fixed), names);
    auto        named = answered();
    auto const *text  = named.result().front().data();
    const Names taken = std::move(named).result();
    EXPECT_EQ(taken.front().data(), text) << "the payload was copied";
}

template <typename T>
class ReplyError : public ::testing::Test {};
using ReplyErrorTypes = ::testing::Types<void, int, std::string, std::unique_ptr<int>>;
TYPED_TEST_SUITE(ReplyError, ReplyErrorTypes);

// An rvalue gives its error away, as result() gives the value: its texts are taken, not copied (Huly QB-1284).
TYPED_TEST(ReplyError, IsOwnedOnRvaluesAndBorrowedOnLvalues) {
    using qb::pg::error::db_error;
    using R = qb::pg::Reply<TypeParam>;
    if constexpr (!std::is_void_v<TypeParam>) {
        static_assert(std::is_same_v<decltype(std::declval<R &>().result()), TypeParam &>);
        static_assert(std::is_same_v<decltype(std::declval<R const &>().result()), TypeParam const &>);
        static_assert(std::is_same_v<decltype(std::declval<R &&>().result()), TypeParam>);
        static_assert(std::is_same_v<decltype(std::declval<R const &&>().result()), TypeParam>);
        static_assert(std::is_same_v<decltype(*std::declval<R &>()), TypeParam &>);
        static_assert(std::is_same_v<decltype(*std::declval<R const &>()), TypeParam const &>);
        static_assert(std::is_same_v<decltype(*std::declval<R &&>()), TypeParam>);
        static_assert(std::is_same_v<decltype(*std::declval<R const &&>()), TypeParam>);
    }
    static_assert(std::is_same_v<decltype(std::declval<R &>().error()), db_error const &>);
    static_assert(std::is_same_v<decltype(std::declval<R const &>().error()), db_error const &>);
    static_assert(std::is_same_v<decltype(std::declval<R const &&>().error()), db_error>);
    static_assert(std::is_same_v<decltype(std::declval<R &&>().error()), db_error>);
    static_assert(noexcept(std::declval<R &&>().error()) && std::is_nothrow_move_constructible_v<db_error>);
    auto       reply = R::failure(db_error{"refused", "ERROR", "23505", std::string(200, 'd')});
    const auto copy  = std::move(std::as_const(reply)).error();
    EXPECT_EQ(copy.detail, std::string(200, 'd'));
    auto const *text  = reply.error().detail.data();
    const auto  taken = std::move(reply).error();
    EXPECT_STREQ(taken.what(), "refused");
    EXPECT_EQ(taken.code, "23505");
    EXPECT_EQ(taken.detail, std::string(200, 'd'));
    EXPECT_EQ(taken.detail.data(), text) << "the text was copied";
}

// A reply that holds no error -- a success, or one made of nothing -- has one to give all the same, 3.3.0's text: the same
// object for every reply, whatever its type, read in place. A copy of it given away leaves it as it was (Huly QB-1284).
TYPED_TEST(ReplyError, OfASuccessIsOneObjectEveryReplyShares) {
    using R           = qb::pg::Reply<TypeParam>;
    const auto worked = [] {
        if constexpr (std::is_void_v<TypeParam>)
            return R::success();
        else
            return R::success(TypeParam{});
    };
    auto reply = worked();
    ASSERT_TRUE(reply.ok());
    auto const *shared = &reply.error();
    EXPECT_STREQ(shared->what(), "unknown error");
    EXPECT_TRUE(shared->code.empty() && shared->detail.empty());
    EXPECT_EQ(&reply.error(), shared) << "reading it made one";
    const R    nothing;
    const auto other = qb::pg::Reply<long>::success(1);
    EXPECT_EQ(&nothing.error(), shared);
    EXPECT_EQ(&other.error(), shared);
    const auto taken = std::move(reply).error();
    EXPECT_STREQ(taken.what(), "unknown error");
    EXPECT_TRUE(reply.ok() && &reply.error() == shared) << "giving it away changed the success";
    const auto again = worked();
    EXPECT_EQ(&again.error(), shared);
    EXPECT_STREQ(again.error().what(), "unknown error") << "given away, the shared one was emptied";
}
