/**
 * @file resultset.cpp
 * @brief Implementation of PostgreSQL result set handling interface
 *
 * This file contains the implementation of classes defined in resultset.h,
 * providing functionality for accessing and manipulating PostgreSQL query results.
 *
 * Implementation details include:
 * - Container interface operations for result sets
 * - Iterator implementations for traversing rows and fields
 * - Field data access and conversion
 * - Result set navigation utilities
 *
 * @see resultset.h
 * @see result_impl.h
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include "./resultset.h"
#include <algorithm>
#include <array>
#include <assert.h>
#include <charconv>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>
#include "./protocol.h"
#include "./result_impl.h"

namespace qb {
namespace pg {

const resultset::size_type      resultset::npos      = std::numeric_limits<resultset::size_type>::max();
const resultset::row::size_type resultset::row::npos = std::numeric_limits<resultset::row::size_type>::max();

//----------------------------------------------------------------------------
// resultset::row implementation - Container-like interface for database rows
//----------------------------------------------------------------------------
resultset::row::size_type
resultset::row::size() const {
    // Return the number of columns in the result set
    return result_->columns_size();
}

bool
resultset::row::empty() const {
    // A row in a valid result set is never empty as it always contains column values
    // (even if they're NULL values)
    return false;
}

resultset::row::const_iterator
resultset::row::begin() const {
    return const_iterator(result_, row_index_, 0);
}

resultset::row::const_iterator
resultset::row::end() const {
    return const_iterator(result_, row_index_, size());
}

resultset::row::const_reverse_iterator
resultset::row::rbegin() const {
    // std::reverse_iterator(it) dereferences *(it - 1), so it must wrap end()/begin()
    // (not size()-1 / npos): rbegin() == reverse_iterator(end()).
    return const_reverse_iterator(end());
}

resultset::row::const_reverse_iterator
resultset::row::rend() const {
    return const_reverse_iterator(begin());
}

resultset::row::reference
resultset::row::operator[](size_type col_index) const {
    // Check the upper bound before constructing a field view.
    // The column count is the first index past the last field.
    size_type col_count = size();
    if (col_index >= col_count) {
        throw std::out_of_range("Column index " + std::to_string(col_index) + " is out of bounds [0.." + std::to_string(col_count) + ")");
    }
    return reference(result_, row_index_, col_index);
}

resultset::row::reference
resultset::row::operator[](std::string const &name) const {
    // index_of_name returns the FULL-WIDTH resultset::size_type (uint32_t); its miss sentinel is
    // npos (0xFFFFFFFF). Assigning that straight into the row's int16_t size_type narrows it to -1,
    // which then slips past `col_index >= col_count` (-1 >= N is false) and returns a bogus field
    // whose misuse only throws a misleading garbage-index error later. Check the miss at full width
    // and raise a clear no-such-column error here instead.
    resultset::size_type const idx = result_->index_of_name(name);
    if (idx == resultset::npos) {
        throw std::out_of_range("No column named '" + name + "' in result set");
    }
    return (*this)[static_cast<size_type>(idx)];
}

//----------------------------------------------------------------------------
// resultset::const_row_iterator implementation - Bidirectional iterator for rows
//----------------------------------------------------------------------------
int
resultset::const_row_iterator::compare(const_row_iterator const &rhs) const {
    if (!(*this) && !rhs) // invalid iterators are equal
        return 0;
    assert(result_ == rhs.result_ && "Cannot compare iterators in different result sets");
    if (row_index_ != rhs.row_index_)
        return (row_index_ < rhs.row_index_) ? -1 : 1;
    return 0;
}

resultset::const_row_iterator &
resultset::const_row_iterator::advance(difference_type distance) {
    if (*this) {
        // movement is defined only for valid iterators
        difference_type target = distance + row_index_;
        if (target < 0 || static_cast<resultset::size_type>(target) > result_->size()) {
            // invalidate the iterator if target position is out of range
            row_index_ = npos;
        } else {
            row_index_ = target;
        }
    } else if (result_) {
        if (distance == 1) {
            // When a non-valid iterator that belongs to a result set
            // is incremented it is moved to the beginning of sequence.
            // This supports the rend() iterator moving to the beginning
            // of sequence when incremented.
            row_index_ = 0;
        } else if (distance == -1) {
            // When a non-valid iterator that belongs to a result set
            // is decremented it is moved to the end of sequence.
            // This supports the end() iterator moving to the end
            // of sequence when decremented.
            row_index_ = result_->size() - 1;
        }
    }
    return *this;
}

//----------------------------------------------------------------------------
// resultset::field implementation - Database field value access
//----------------------------------------------------------------------------
std::string const &
resultset::field::name() const {
    assert(result_ && "Cannot get field name not bound to result set");
    return result_->field_name(field_index_);
}

field_description const &
resultset::field::description() const {
    assert(result_ && "Cannot get field description not bound to result set");
    return result_->field(field_index_);
}

bool
resultset::field::is_null() const {
    return result_->is_null(row_index_, field_index_);
}

field_buffer
resultset::field::input_buffer() const {
    return result_->at(row_index_, field_index_);
}

bool
resultset::field::read(std::span<const byte> &bytes) const {
    return result_->pimpl_->read(row_index_, field_index_, bytes);
}

std::span<const std::byte>
resultset::field::view() const {
    const field_buffer buffer = input_buffer();
    const auto         sz     = static_cast<std::size_t>(buffer.end() - buffer.begin());
    if (sz == 0)
        return {};
    return std::span<const std::byte>(reinterpret_cast<const std::byte *>(&*buffer.begin()), sz);
}

std::string_view
resultset::field::text() const {
    const field_buffer buffer = input_buffer();
    const auto         sz     = static_cast<std::size_t>(buffer.end() - buffer.begin());
    if (sz == 0)
        return {};
    return std::string_view(reinterpret_cast<const char *>(&*buffer.begin()), sz);
}

std::string_view
resultset::field::jsonb_text() const {
    if (is_null())
        throw error::value_is_null(name());
    if (description().type_oid != oid::jsonb)
        throw error::client_error("field '" + name() + "' is not JSONB");

    switch (description().format_code) {
        case protocol_data_format::Text: {
            const auto value = text();
            if (value.empty())
                throw error::client_error("field '" + name() + "' has an empty JSONB text payload");
            return value;
        }
        case protocol_data_format::Binary: {
            const auto wire = view();
            if (wire.size() < 2 || wire.front() != std::byte{1})
                throw error::client_error("field '" + name() + "' has an unsupported JSONB binary version or empty payload");
            return std::string_view(reinterpret_cast<const char *>(wire.data() + 1), wire.size() - 1);
        }
        default:
            throw error::client_error("field '" + name() + "' has an unsupported JSONB result format");
    }
}

std::string
resultset::field::jsonb_text_copy() const {
    return std::string(jsonb_text());
}

//----------------------------------------------------------------------------
// resultset::const_field_iterator implementation - Bidirectional iterator for fields
//----------------------------------------------------------------------------
int
resultset::const_field_iterator::compare(const_field_iterator const &rhs) const {
    if (!(*this) && !rhs) // invalid iterators are equal
        return 0;
    assert(result_ == rhs.result_ && "Cannot compare iterators in different result sets");
    assert(row_index_ == rhs.row_index_ && "Cannot compare iterators in different data rows");
    if (field_index_ != rhs.field_index_)
        return field_index_ < rhs.field_index_ ? -1 : 1;
    return 0;
}

resultset::const_field_iterator &
resultset::const_field_iterator::advance(difference_type distance) {
    if (*this) {
        // movement is defined only for valid iterators
        difference_type target = distance + field_index_;
        if (target < 0 || target > result_->columns_size()) {
            // invalidate the iterator if target position is out of range
            field_index_ = row::npos;
        } else {
            field_index_ = target;
        }
    } else if (result_) {
        if (distance == 1) {
            // When a non-valid iterator that belongs to a result set
            // is incremented it is moved to the beginning of sequence.
            // This supports the rend() iterator moving to the beginning
            // of sequence when incremented.
            field_index_ = 0;
        } else if (distance == -1) {
            // When a non-valid iterator that belongs to a result set
            // is decremented it is moved to the end of sequence.
            // This supports the end() iterator moving to the end
            // of sequence when decremented.
            field_index_ = result_->columns_size() - 1;
        }
    }
    return *this;
}

//----------------------------------------------------------------------------
// resultset implementation - Core functionality for PostgreSQL result set handling
//----------------------------------------------------------------------------
namespace {
/// What a resultset no statement filled reads: no row, no column. One object for each image that links the module, never
/// destroyed, that nothing writes once it is made -- the names' cache, built at the first lookup, is built here --, whatever
/// the threads that read it.
detail::result_impl const &
no_rows() noexcept {
    static detail::result_impl const *const made = [] {
        auto const *const none = new detail::result_impl{};
        static_cast<void>(none->column_index_of({}));
        return none;
    }();
    return *made;
}
[[maybe_unused]] auto const &no_rows_made = no_rows(); // used here, as the image is initialized: no answer is the first to ask
} // namespace

// Neither owns what it reads, and neither allocates: a shared_ptr of no owner that points at it.
resultset::resultset() noexcept
    : pimpl_(std::shared_ptr<const detail::result_impl>{}, &no_rows()) {}

resultset::resultset(result_impl_ptr impl) noexcept
    : pimpl_(std::shared_ptr<const detail::result_impl>{}, impl) {}

resultset
resultset::deep_snapshot() const {
    resultset snap; // what an answer of no column, no row and no count reads as: nothing is asked for it
    if (pimpl_ && (!pimpl_->row_description().empty() || !pimpl_->empty() || pimpl_->rows_affected() != 0))
        snap.pimpl_ = pimpl_->snapshot();
    return snap;
}

resultset::size_type
resultset::size() const {
    return pimpl_->size();
}

bool
resultset::empty() const {
    return pimpl_->empty();
}

resultset::const_iterator
resultset::begin() const {
    return const_iterator(this, 0);
}

resultset::const_iterator
resultset::end() const {
    return const_iterator(this, size());
}

resultset::const_reverse_iterator
resultset::rbegin() const {
    // std::reverse_iterator(it) dereferences *(it - 1), so it must wrap end()/begin()
    // (not size()-1 / npos): rbegin() == reverse_iterator(end()).
    return const_reverse_iterator(end());
}

resultset::const_reverse_iterator
resultset::rend() const {
    return const_reverse_iterator(begin());
}

resultset::reference
resultset::front() const {
    assert(size() > 0 && "Cannot get row in an empty resultset");
    // Return the first row in the result set
    return row(this, 0);
}

resultset::reference
resultset::back() const {
    assert(size() > 0 && "Cannot get row in an empty resultset");
    // Return the last row in the result set
    return row(this, size() - 1);
}

resultset::reference
resultset::operator[](size_type index) const {
    assert(index < size() && "Index is out of bounds");
    return row(this, index);
}

resultset::reference
resultset::at(size_type index) const {
    if (index >= size()) {
        throw std::out_of_range("resultset::at: index " + std::to_string(index) + " out of range [0.." + std::to_string(size()) + ")");
    }
    return row(this, index);
}

resultset::row::size_type
resultset::columns_size() const {
    // Return the number of columns in the result set
    return pimpl_->row_description().size();
}

row_description_type const &
resultset::row_description() const {
    // Return the metadata about the columns in the result set
    return pimpl_->row_description();
}

resultset::size_type
resultset::index_of_name(std::string const &name) const {
    // OPTIMIZED: O(1) cached lookup vs O(n) linear search (P0-11 fix)
    // Uses lazily-built hash map in result_impl for average O(1) access
    usmallint index = pimpl_->column_index_of(name);
    if (index == static_cast<usmallint>(-1)) {
        return npos;
    }
    return static_cast<size_type>(index);
}

field_description const &
resultset::field(size_type col_index) const {
    // Get field description by index with range checking via std::vector::at
    return pimpl_->row_description().at(col_index);
}

field_description const &
resultset::field(std::string const &name) const {
    // Linear search for the field description by name
    for (field_description const &fd : pimpl_->row_description()) {
        if (fd.name == name)
            return fd;
    }
    // Throw an exception if no field with the given name exists
    throw std::runtime_error("No field with name '" + name + "' found in result set");
}

std::string const &
resultset::field_name(size_type index) const {
    // Get the name of a field by its index
    return field(index).name;
}

field_buffer
resultset::at(size_type r, row::size_type c) const {
    // Get the value buffer at the specified row and column
    return pimpl_->at(r, c);
}

bool
resultset::is_null(size_type r, row::size_type c) const {
    // Check if the value at the specified row and column is NULL
    return pimpl_->is_null(r, c);
}

int64_t
resultset::rows_affected() const {
    return pimpl_->rows_affected();
}

namespace {

template <typename T>
std::string
binary_field_text(const resultset::row::value_type &field) {
    return detail::TypeConverter<T>::to_text(field.as<T>());
}

/// A date or a timestamp column, written from its value: `qb::wall_time` holds neither every date PostgreSQL does nor its
/// infinities, and json() has a text for each row.
template <typename AppendValue>
std::string
binary_temporal_text(const resultset::row::value_type &field, AppendValue append_value) {
    const auto  wire = field.view();
    std::string text;
    append_value(text, std::span<const byte>(reinterpret_cast<const byte *>(wire.data()), wire.size()));
    return text;
}

std::int32_t
array_header_int(std::span<const std::byte> wire, std::size_t offset) {
    if (offset > wire.size() || wire.size() - offset < sizeof(std::int32_t))
        detail::throw_client_error("results::json(): truncated binary array header");
    std::int32_t network;
    std::memcpy(&network, wire.data() + offset, sizeof(network));
    return qb::endian::from_big_endian(network);
}

void
append_array_bound(std::string &out, std::int32_t length, std::int32_t lower) {
    if (length <= 0)
        detail::throw_client_error("results::json(): invalid dimension size for a bounded binary array");
    const std::int64_t upper = static_cast<std::int64_t>(lower) + length - 1;
    if (upper < std::numeric_limits<std::int32_t>::min() || upper > std::numeric_limits<std::int32_t>::max())
        detail::throw_client_error("results::json(): binary array upper bound overflows int32");
    char digits[11]; // an int32 in decimal
    out += '[';
    out.append(digits, std::to_chars(std::begin(digits), std::end(digits), lower).ptr);
    out += ':';
    out.append(digits, std::to_chars(std::begin(digits), std::end(digits), static_cast<std::int32_t>(upper)).ptr);
    out += ']';
}

// What separates two runs of an array's last dimension, in row order: a brace closes the run and each dimension above it that
// ends there and, after the comma, one opens for each. For each dimension above the last, `written` counts its elements already
// written and `lengths` holds how many it has. False once the array is written.
bool
next_array_run(std::string &out, std::span<std::int32_t> written, std::span<const std::int32_t> lengths) {
    auto open = written.size(); // the dimensions that go on
    while (open && ++written[open - 1] == lengths[open - 1])
        written[--open] = 0;
    if (!open)
        return false;
    const auto braces = written.size() - open + 1;
    out.append(braces, '}');
    out += ',';
    out.append(braces, '{');
    return true;
}

// Keep the dimensions on the wire. A flat vector cannot represent the nested
// braces or the lower bound of each dimension. Walk the elements once in row order.
template <typename AppendElement>
std::string
render_binary_array(const resultset::row::value_type &field, AppendElement append_element) {
    const auto    wire           = field.view();
    const auto    ndim           = array_header_int(wire, 0);
    constexpr int max_dimensions = 6; // PostgreSQL MAXDIM
    if (ndim < 0 || ndim > max_dimensions || wire.size() < 12)
        detail::throw_client_error("results::json(): invalid binary array header");
    std::size_t pos = 12 + 8 * static_cast<std::size_t>(ndim);
    if (pos > wire.size())
        detail::throw_client_error("results::json(): truncated binary array dimensions");
    std::array<std::int32_t, max_dimensions> lengths{};
    bool                                     bounded   = false;
    auto                                     remaining = (wire.size() - pos) / 4; // at least one int32 length per element
    for (int i = 0; i < ndim; ++i) {
        const auto n     = array_header_int(wire, 12 + 8 * i);
        const auto lower = array_header_int(wire, 16 + 8 * i);
        if (!n && ndim == 1 && lower == 1 && pos == wire.size())
            return "{}"; // the parameter encoder also writes an empty 1-D array
        if (n <= 0 || static_cast<std::size_t>(n) > remaining)
            detail::throw_client_error("results::json(): invalid binary array dimension");
        remaining /= static_cast<std::size_t>(n);
        lengths[i] = n;
        bounded |= lower != 1;
    }

    std::string out;
    out.reserve(2 * wire.size());
    if (bounded) {
        for (int i = 0; i < ndim; ++i)
            append_array_bound(out, lengths[i], array_header_int(wire, 16 + 8 * i));
        out += '=';
    }
    // The last dimension runs once for each element of the dimensions above it: its elements are written here, in one loop for
    // every depth, and next_array_run writes between two runs the braces that close and open there. An array without a dimension
    // is written as an empty one.
    const auto                               depth = static_cast<std::size_t>(ndim ? ndim : 1);
    std::array<std::int32_t, max_dimensions> written{};
    out.append(depth, '{');
    do {
        for (int i = 0; i < lengths[depth - 1]; ++i) {
            if (i)
                out += ',';
            const auto length = array_header_int(wire, pos);
            pos += 4;
            if (length == -1) {
                out.append("NULL", 4);
                continue;
            }
            if (length < 0 || static_cast<std::size_t>(length) > wire.size() - pos)
                detail::throw_client_error("results::json(): invalid binary array element length");
            const auto size = static_cast<std::size_t>(length);
            append_element(out, std::string_view{reinterpret_cast<const char *>(wire.data() + pos), size});
            pos += size;
        }
    } while (next_array_run(out, std::span{written}.first(depth - 1), std::span{lengths}.first(depth - 1)));
    out.append(depth, '}');
    if (pos != wire.size())
        detail::throw_client_error("results::json(): trailing bytes after binary array");
    return out;
}

template <typename T>
std::string
binary_array_text(const resultset::row::value_type &field) {
    return render_binary_array(field, [](std::string &out, std::string_view element) {
        detail::append_pg_binary_element<T>(out, std::span<const byte>(element.data(), element.size()));
    });
}

// PostgreSQL array_out treats only ASCII whitespace and array syntax specially.
// A quoted "NULL" (in any case) must remain distinct from a missing element.
bool
needs_array_quotes(std::string_view text) {
    if (text.empty())
        return true;
    if (text.size() == 4 && (text[0] | 32) == 'n' && (text[1] | 32) == 'u' && (text[2] | 32) == 'l' && (text[3] | 32) == 'l')
        return true;
    static constexpr auto special = [] {
        std::array<bool, 256> table{};
        for (const unsigned char c : std::string_view{"{},\"\\ \t\n\r\f\v"})
            table[c] = true;
        return table;
    }();
    for (const unsigned char c : text)
        if (special[c])
            return true;
    return false;
}

void
append_text_array_element(std::string &out, std::string_view element) {
    if (needs_array_quotes(element))
        detail::append_pg_array_quoted(out, element);
    else
        out += element;
}

std::string
binary_timestamp_array_text(const resultset::row::value_type &field, bool with_zone) {
    // Each element as its column would be, quoted for the space in it as array_out quotes: an infinity has none.
    return render_binary_array(field, [with_zone](std::string &out, std::string_view element) {
        const std::size_t start = out.size();
        out += '"';
        detail::append_pg_timestamp(out, std::span<const byte>(element.data(), element.size()), with_zone);
        if (out.find(' ', start) == std::string::npos)
            out.erase(start, 1);
        else
            out += '"';
    });
}

std::string
binary_json_array_text(const resultset::row::value_type &field, bool jsonb) {
    // Apply array quoting directly to the wire text. A JSON DOM could round
    // long decimals or rewrite whitespace that affects the quoting decision.
    return render_binary_array(field, [jsonb](std::string &out, std::string_view element) {
        if (jsonb) {
            if (element.size() < 2 || element.front() != '\x01')
                detail::throw_client_error("results::json(): unsupported JSONB array element version or empty payload");
            element.remove_prefix(1);
        } else if (element.empty()) {
            detail::throw_client_error("results::json(): empty JSON array element payload");
        }
        append_text_array_element(out, element);
    });
}

std::string
json_field_text(const resultset::row::value_type &field, const field_description &column) {
    if (column.format_code == protocol_data_format::Text)
        return std::string(field.text());

    if (column.format_code != protocol_data_format::Binary)
        throw error::client_error("results::json(): unsupported result format for column '" + column.name + "'");

    // Bind requests binary only for the OIDs in common.h's result-format whitelist.
    // Decode by the column OID before rendering a JSON string; as<std::string>()
    // deliberately returns the raw bytes for binary fields.
    switch (column.type_oid) {
        case oid::boolean:
            return binary_field_text<bool>(field);
        case oid::int2:
            return binary_field_text<smallint>(field);
        case oid::int4:
            return binary_field_text<integer>(field);
        case oid::int8:
            return binary_field_text<bigint>(field);
        case oid::float4:
            return binary_field_text<float>(field);
        case oid::float8:
            return binary_field_text<double>(field);
        case oid::numeric:
            return binary_field_text<detail::numeric>(field);
        case oid::bytea:
            return binary_field_text<std::vector<std::byte>>(field);
        case oid::uuid:
            return binary_field_text<qb::uuid>(field);
        case oid::jsonb:
            return field.jsonb_text_copy();
        case oid::date:
            return binary_temporal_text(field, detail::append_pg_date);
        case oid::time:
        case oid::timetz: {
            const bool with_zone = column.type_oid == oid::timetz;
            return binary_temporal_text(
                field, [with_zone](std::string &out, std::span<const byte> value) { detail::append_pg_time(out, value, with_zone); });
        }
        case oid::timestamp:
        case oid::timestamptz: {
            // An instant is written in UTC, with its zone; a timestamp has none.
            const bool with_zone = column.type_oid == oid::timestamptz;
            return binary_temporal_text(
                field, [with_zone](std::string &out, std::span<const byte> value) { detail::append_pg_timestamp(out, value, with_zone); });
        }
        case oid::interval:
            return binary_temporal_text(field,
                                        [](std::string &out, std::span<const byte> value) { detail::append_pg_interval(out, value, false); });
        case oid::interval_array:
            return render_binary_array(field, [](std::string &out, std::string_view element) {
                detail::append_pg_interval(out, {element.data(), element.size()}, true);
            });
        case oid::boolean_array:
            return binary_array_text<bool>(field);
        case oid::int2_array:
            return binary_array_text<smallint>(field);
        case oid::int4_array:
            return binary_array_text<integer>(field);
        case oid::int8_array:
            return binary_array_text<bigint>(field);
        case oid::float4_array:
            return binary_array_text<float>(field);
        case oid::float8_array:
            return binary_array_text<double>(field);
        case oid::text_array:
        case oid::varchar_array:
            // A lambda, as for the other arrays: called through its address, the function is not inlined, and with MSVC the element
            // it is handed through memory is read back as one value of 16 octets before its two stores have ended (Huly QB-1452).
            return render_binary_array(field, [](std::string &out, std::string_view element) { append_text_array_element(out, element); });
        case oid::uuid_array:
            return binary_array_text<qb::uuid>(field);
        case oid::time_array:
        case oid::timetz_array: {
            const bool with_zone = column.type_oid == oid::timetz_array;
            return render_binary_array(field, [with_zone](std::string &out, std::string_view element) {
                detail::append_pg_time(out, {element.data(), element.size()}, with_zone);
            });
        }
        case oid::timestamp_array:
        case oid::timestamptz_array:
            return binary_timestamp_array_text(field, column.type_oid == oid::timestamptz_array);
        case oid::numeric_array:
            return binary_array_text<detail::numeric>(field);
        case oid::json_array:
            return binary_json_array_text(field, false);
        case oid::jsonb_array:
            return binary_json_array_text(field, true);
        default:
            throw error::client_error("results::json(): unsupported binary type OID " + std::to_string(static_cast<int>(column.type_oid))
                                      + " for column '" + column.name + "'");
    }
}

} // namespace

qb::json
resultset::json() const {
    qb::json::array_t result;
    result.reserve(size());

    for (const auto row : *this) {
        qb::json row_obj = qb::json::object();
        for (const auto field : row) {
            const auto &column   = field.description();
            row_obj[column.name] = field.is_null() ? qb::json(nullptr) : qb::json(json_field_text(field, column));
        }
        result.push_back(std::move(row_obj));
    }

    return result;
}

} // namespace pg
} // namespace qb
