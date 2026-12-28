/**
 * @file param_unserializer.h
 * @brief Modern PostgreSQL result deserialization
 *
 * Provides a clean, direct approach to deserialize PostgreSQL binary protocol
 * to C++ types without replacing existing functionality. This class handles
 * the conversion from wire format to native C++ types, supporting both
 * text and binary data formats from PostgreSQL.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <qb/system/endian.h>

#include "./common.h"
#include "./error.h"
#include "./pg_types.h"

namespace qb::pg::detail {

/**
 * @brief Modern parameter deserializer for PostgreSQL binary protocol
 *
 * This class provides functionality to extract and convert values from
 * PostgreSQL's binary wire format into C++ native types. It handles the
 * low-level binary data parsing and conversion, supporting both text and
 * binary protocol formats.
 */
class ParamUnserializer {
public:
    /**
     * @brief Default constructor
     */
    ParamUnserializer() = default;

    /**
     * @brief Default destructor
     */
    ~ParamUnserializer() = default;

    /**
     * @brief Type trait to detect if a type is std::optional
     *
     * Used to provide specialized handling for nullable types.
     *
     * @tparam T The type to check
     */
    template <typename T>
    struct is_optional : std::false_type {};

    /**
     * @brief Specialization of is_optional for std::optional types
     *
     * @tparam T The type wrapped by std::optional
     */
    template <typename T>
    struct is_optional<std::optional<T>> : std::true_type {};

    /**
     * @brief Read a 2-byte integer from a binary buffer
     *
     * Extracts a smallint (int16_t) value from the provided binary buffer,
     * handling endianness conversion if necessary.
     *
     * @param buffer The buffer containing binary data
     * @return smallint The extracted 2-byte integer value
     * @throws error::client_error If the buffer holds fewer octets than the value has
     */
    smallint
    read_smallint(std::span<const byte> buffer) {
        return read_fixed<smallint>(buffer, "Buffer too small for smallint");
    }

    /**
     * @brief Read a 4-byte integer from a binary buffer
     *
     * Extracts an integer (int32_t) value from the provided binary buffer,
     * handling endianness conversion if necessary.
     *
     * @param buffer The buffer containing binary data
     * @return integer The extracted 4-byte integer value
     * @throws error::client_error If the buffer holds fewer octets than the value has
     */
    integer
    read_integer(std::span<const byte> buffer) {
        return read_fixed<integer>(buffer, "Buffer too small for integer");
    }

    /**
     * @brief Read an 8-byte integer from a binary buffer
     *
     * Extracts a bigint (int64_t) value from the provided binary buffer,
     * handling endianness conversion if necessary.
     *
     * @param buffer The buffer containing binary data
     * @return bigint The extracted 8-byte integer value
     * @throws error::client_error If the buffer holds fewer octets than the value has
     */
    bigint
    read_bigint(std::span<const byte> buffer) {
        return read_fixed<bigint>(buffer, "Buffer too small for bigint");
    }

    /**
     * @brief Read a single-precision floating point value from a binary buffer
     *
     * Extracts a float value from the provided binary buffer,
     * handling endianness conversion if necessary.
     *
     * @param buffer The buffer containing binary data
     * @return float The extracted single-precision floating point value
     * @throws error::client_error If the buffer holds fewer octets than the value has
     */
    float
    read_float(std::span<const byte> buffer) {
        return std::bit_cast<float>(read_fixed<std::uint32_t>(buffer, "Buffer too small for float"));
    }

    /**
     * @brief Read a double-precision floating point value from a binary buffer
     *
     * Extracts a double value from the provided binary buffer,
     * handling endianness conversion if necessary.
     *
     * @param buffer The buffer containing binary data
     * @return double The extracted double-precision floating point value
     * @throws error::client_error If the buffer holds fewer octets than the value has
     */
    double
    read_double(std::span<const byte> buffer) {
        return std::bit_cast<double>(read_fixed<std::uint64_t>(buffer, "Buffer too small for double"));
    }

    /**
     * @brief Read a string from a binary buffer
     *
     * Extracts a string value from the provided binary buffer.
     * This is a generic method that can handle both text and binary formats.
     *
     * @param buffer The buffer containing string data
     * @return std::string The extracted string value
     */
    std::string read_string(std::span<const byte> buffer);

    /**
     * @brief Read a string in text format from a binary buffer
     *
     * Extracts a string value from the provided binary buffer,
     * specifically handling PostgreSQL's text format.
     *
     * @param buffer The buffer containing text-formatted string data
     * @return std::string The extracted string value
     */
    std::string read_text_string(std::span<const byte> buffer);

    /**
     * @brief Read a string in binary format from a binary buffer
     *
     * Extracts a string value from the provided binary buffer,
     * specifically handling PostgreSQL's binary format.
     *
     * @param buffer The buffer containing binary-formatted string data
     * @return std::string The extracted string value
     */
    std::string read_binary_string(std::span<const byte> buffer);

    /**
     * @brief Read a boolean value from a binary buffer
     *
     * Extracts a boolean value from the provided binary buffer.
     * In PostgreSQL's binary format, booleans are represented as a single byte.
     *
     * @param buffer The buffer containing boolean data
     * @return bool The extracted boolean value
     */
    bool read_bool(std::span<const byte> buffer);

private:
    /// The first octets of @p buffer as a @p T, which PostgreSQL sends big-endian; `error::client_error{too_small}` where it holds
    /// fewer than a T has. Defined here, with the five reads above, so that a converter is a few instructions where it is called.
    /// Out of line, with MSVC, a read is handed its span through memory, and a converter that is not inlined copies those sixteen
    /// octets in one load after its caller wrote them as two: that load is not forwarded, it waits for both writes to retire,
    /// 5.5 ns for each element of an array on a Core i9-12900K (Huly QB-1452).
    template <typename T>
    [[nodiscard]] static T
    read_fixed(std::span<const byte> buffer, char const *too_small) {
        if (buffer.size() < sizeof(T))
            throw_client_error(too_small);
        // memcpy, not a union whose other member is read: that is undefined.
        T value;
        std::memcpy(&value, buffer.data(), sizeof(T));
        return qb::endian::from_big_endian(value);
    }
};

} // namespace qb::pg::detail
