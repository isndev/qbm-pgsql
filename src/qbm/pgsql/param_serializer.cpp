/**
 * @file param_serializer.cpp
 * @brief Implementation of the PostgreSQL parameter serializer
 *
 * Out-of-line definitions for the non-template members of
 * qb::pg::detail::ParamSerializer. These bodies handle the low-level encoding
 * of C++ values into the PostgreSQL binary wire format (length prefixes and
 * big-endian payloads). The template members (add_param, serialize_params,
 * add_vector, ...) remain in the header.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include <limits>
#include <stdexcept>

#include "./param_serializer.h"

namespace qb::pg::detail {

void
ParamSerializer::throw_too_long() const {
    throw std::length_error("pgsql: parameter $" + std::to_string(param_types_.size())
                            + " is longer than a PostgreSQL message can say (2 GiB)");
}

// append_octets() and append_fixed() are the writers the TypeConverter encoders use (type_converter.h): one form of a
// value on the wire, and one check that its length can be said.

void
ParamSerializer::add_string_vector(const std::vector<std::string> &values) {
    // OPTIMIZED: Reserve space to avoid O(n²) reallocations (P0-3 fix)
    // Estimate: average 4 bytes for length + 20 bytes per string
    param_types_.reserve(param_types_.size() + values.size());
    size_t estimated_bytes = values.size() * 4; // length headers
    for (const auto &value : values) {
        estimated_bytes += value.size();
    }
    params_buffer_.reserve(params_buffer_.size() + estimated_bytes);

    // For each string, we add a parameter of text type
    // to get the exact format that PostgreSQL expects for VALUES ($1),($2),...
    for (const auto &value : values) {
        // Add the OID type
        param_types_.push_back(25); // text (was oid::text)

        // Its length and its bytes, without a terminator
        append_octets(params_buffer_, value.data(), value.size());
    }
}

void
ParamSerializer::write_smallint(std::vector<byte> &buffer, smallint value) {
    smallint    networkValue = qb::endian::to_big_endian(value);
    const byte *bytes        = reinterpret_cast<const byte *>(&networkValue);
    buffer.insert(buffer.end(), bytes, bytes + sizeof(smallint));
}

void
ParamSerializer::write_smallint_at(std::vector<byte> &buffer, size_t pos, smallint value) {
    smallint    networkValue = qb::endian::to_big_endian(value);
    const byte *bytes        = reinterpret_cast<const byte *>(&networkValue);
    std::copy(bytes, bytes + sizeof(smallint), buffer.begin() + pos);
}

void
ParamSerializer::write_integer(std::vector<byte> &buffer, integer value) {
    integer     networkValue = qb::endian::to_big_endian(value);
    const byte *bytes        = reinterpret_cast<const byte *>(&networkValue);
    buffer.insert(buffer.end(), bytes, bytes + sizeof(integer));
}

void
ParamSerializer::write_null() {
    // -1 represents NULL in PostgreSQL binary protocol
    write_integer(params_buffer_, -1);
}

void
ParamSerializer::write_bool(bool value) {
    append_fixed(params_buffer_, value);
}

void
ParamSerializer::write_smallint(smallint value) {
    append_fixed(params_buffer_, value);
}

void
ParamSerializer::write_integer(integer value) {
    append_fixed(params_buffer_, value);
}

void
ParamSerializer::write_bigint(bigint value) {
    append_fixed(params_buffer_, value);
}

void
ParamSerializer::write_float(float value) {
    append_fixed(params_buffer_, value);
}

void
ParamSerializer::write_double(double value) {
    append_fixed(params_buffer_, value);
}

// A text goes as its length and its bytes, without a null terminator.
void
ParamSerializer::write_string(const std::string &value) {
    append_octets(params_buffer_, value.data(), value.size());
}

void
ParamSerializer::write_string_view(std::string_view value) {
    append_octets(params_buffer_, value.data(), value.size());
}

void
ParamSerializer::write_cstring(const char *value) {
    append_octets(params_buffer_, value, std::strlen(value));
}

void
ParamSerializer::write_byte_array(const byte *data, size_t size) {
    append_octets(params_buffer_, data, size);
}

} // namespace qb::pg::detail
