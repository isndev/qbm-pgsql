/**
 * @file resultset.h
 * @brief PostgreSQL result set handling interface
 *
 * This file defines the classes and interfaces for accessing and manipulating
 * PostgreSQL query results. It provides:
 *
 * - Container-like access to query result rows and fields
 * - Bidirectional iteration over result rows and fields
 * - Type-safe conversion of field values to C++ native types
 * - Field access by name or position
 * - Support for tuple-based data extraction
 *
 * The implementation follows standard C++ container patterns to provide
 * a familiar and idiomatic interface for working with database results.
 *
 * Key features:
 * - Standard container interface with iterators
 * - Type conversion with error handling
 * - Support for NULL values through std::optional
 * - Row-to-tuple conversion utilities
 * - Field metadata access
 *
 * @see the merged definitions at the tail of this file (was: resultset.inl)
 * @see field.h
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <istream>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>
#include <qb/json.h>
#include <qb/system/parse.h>
#include "./common.h"
#include "./data_iterator.h"
#include "./error.h"
#include "./field_reader.h"
#include "./protocol_io_traits.h"
#include "./type_converter.h"

namespace qb {
namespace pg {

namespace detail {
class result_impl;

/// Trait: is T a std::tuple specialization? (used to constrain row::as<Tuple>())
template <typename>
struct is_tuple : std::false_type {};
template <typename... Ts>
struct is_tuple<std::tuple<Ts...>> : std::true_type {};
} // namespace detail

/**
 * Result set.
 * Provides access to query results returned from PostgreSQL.
 *
 * This class offers a complete interface for working with result sets:
 * - Random access to rows via indexing operators
 * - Bidirectional iteration through rows and fields
 * - Access to field metadata and type information
 * - Conversion of field values to native C++ types
 * - Support for NULL values through std::optional
 *
 * The resultset follows standard C++ container patterns with iterators,
 * making it intuitive to use with modern C++ idioms including range-based for loops.
 *
 * Usage example:
 * @code
 * void
 * handle_results(transaction_ptr tran, resultset res, bool complete)
 * {
 *     if (complete) { // This is the last callback for the command
 *         // C++11 style iteration
 *         for (resultset::row const& row : res) {
 *             for (resultset::field const& field : row) {
 *                 // Process each field
 *             }
 *         }
 *
 *         // Oldschool iteration
 *        for (resultset::const_iterator row = res.begin(); row != res.end(); ++row) {
 *            // Do something with the row
 *            for (resultset::const_field_iterator f = row.begin(); f != row.end(); ++f)
 * {
 *               // Process each field
 *            }
 *        }
 *     }
 * }
 * @endcode
 */
class resultset {
public:
    //@{
    /** @name Size types definitions */
    typedef uinteger       size_type;
    typedef std::ptrdiff_t difference_type; ///< The row iterator's: holds any two row ordinals' difference
    //@}

    class row;

    class field;

    class const_row_iterator;

    /** Shared pointer to internal implementation */
    typedef detail::result_impl *result_impl_ptr;

    //@{
    /** @name Row container concept */
    typedef const_row_iterator                    const_iterator;
    typedef std::reverse_iterator<const_iterator> const_reverse_iterator;

    typedef row              value_type;
    typedef const value_type reference;
    typedef const_iterator   pointer;
    //@}

    //@{
    /** @name Field iterators */
    class const_field_iterator;

    typedef std::reverse_iterator<const_field_iterator> const_reverse_field_iterator;
    //@}

private:
    typedef resultset const *result_pointer;

public:
    /** @brief Not-a-position constant */
    static const size_type npos;

public:
    /**
     * @brief Construct an empty resultset
     */
    resultset();

    /**
     * @brief Constructs a resultset with the pointer to internal implementation
     * Used internally by the library
     * @param Shared pointer to result set
     */
    resultset(result_impl_ptr);

    /**
     * @brief Deep copy of row data and column metadata (for async hand-off, e.g. query awaiter).
     */
    [[nodiscard]] resultset deep_snapshot() const;
    //@{
    /** @name Row-wise container interface */
    size_type size() const;  /**< Number of rows */
    bool      empty() const; /**< Is the result set empty */

    const_iterator begin() const; /**< Iterator to the beginning of rows sequence */
    const_iterator end() const;   /**< Iterator past the end of rows sequence. */

    const_reverse_iterator rbegin() const; /**< Iterator to the beginning of rows sequence in reverse order */
    const_reverse_iterator rend() const;   /**< Iterator past the end of of rows sequence in reverse order */

    /**
     * Get the first row in the result set.
     * Will raise an assertion if the result set is empty.
     * @return
     */
    reference front() const;

    /**
     * Get the last row in the result set.
     * Will raise an assertion if the result set is empty.
     * @return
     */
    reference back() const;

    /**
     * Access a row by index.
     * In case of index out-of-range situation will rase an assertion
     * @param index index of the row
     * @return @c row object
     */
    reference operator[](size_type index) const;

    /**
     * Assess a row by index (range checking)
     * In case of index out-of-range will throw an exception
     * @param index index of the row
     * @return @c row object
     */
    reference at(size_type index) const;
    //@}

    //@{
    /** @name Typed row mapping */
    /**
     * @brief The first row decoded as a std::tuple<Ts...>, or std::nullopt if the
     *        result set is empty.
     *
     * @code
     *   if (auto r = res.one<int, std::string>()) { auto [id, name] = *r; ... }
     * @endcode
     */
    template <typename... Ts>
    [[nodiscard]] std::optional<std::tuple<Ts...>>
    one() const {
        if (empty())
            return std::nullopt;
        return (*this)[0].template as<std::tuple<Ts...>>();
    }

    /**
     * @brief Every row decoded as a std::tuple<Ts...> (eager). Enables typed
     *        structured-binding iteration:
     *
     * @code
     *   for (auto [id, name] : res.all<int, std::string>()) { ... }
     * @endcode
     */
    template <typename... Ts>
    [[nodiscard]] std::vector<std::tuple<Ts...>>
    all() const {
        std::vector<std::tuple<Ts...>> out;
        out.reserve(static_cast<std::size_t>(size()));
        for (const auto &r : *this)
            out.push_back(r.template as<std::tuple<Ts...>>());
        return out;
    }

    /**
     * @brief A lazy view of the rows as std::tuple<Ts...> (no intermediate copy of
     *        the whole set). Borrows this result set, so it must outlive the view.
     *
     * @code
     *   for (auto [id, name] : res.rows<int, std::string>()) { ... }
     * @endcode
     */
    template <typename... Ts>
    [[nodiscard]] auto
    rows() const {
        return std::ranges::subrange(begin(), end()) | std::views::transform([](const auto &r) { return r.template as<std::tuple<Ts...>>(); });
    }
    //@}

    //@{
    /** @name Result checking */
    /**
     * Syntactic sugar operator for checking the result set
     * @code
     * void result_callback(resultset r)
     * {
     *         if (r) {
     *             // Do something with the result
     *         }
     * }
     * @endcode
     */
    operator bool() const {
        return !empty();
    }

    /**
     * Syntactic sugar operator for checking the result set
     * @code
     * void result_callback(resultset r)
     * {
     *         if (!r) {
     *             // Handle the situation of an empty result set
     *         }
     * }
     * @endcode
     */
    bool
    operator!() const {
        return empty();
    }
    //@}

    /**
     * @brief Returns the number of rows affected by the last command
     *
     * For INSERT, UPDATE, DELETE commands returns the number of rows affected.
     * For SELECT returns the number of rows returned.
     * Returns 0 when this information is unavailable.
     *
     * @return int64_t Number of rows affected or returned
     */
    int64_t rows_affected() const;

    /**
     * @brief Convert the result set to a JSON array
     *
     * Converts the entire result set to a JSON array of objects where each object
     * represents a row and contains field name/value pairs.
     * Every present value is a JSON string, decoded by column OID when the wire
     * format is binary. SQL NULL is JSON null; an unsupported binary OID throws
     * error::client_error instead of exporting raw bytes.
     *
     * @return qb::json JSON array containing the result set data
     */
    qb::json json() const;

public:
    //@{
    /** @name Data access classes */
    /**
     * Represents a data row in the result set.
     *
     * This class provides a view into a row of the result set.
     * It doesn't hold any data except a pointer to the result set
     * and the data row index. Must not outlive the parent result set.
     *
     * Key features:
     * - Container-like interface for fields with iterators
     * - Access to fields by index or name
     * - Conversion of entire row to tuple with type conversion
     * - Lightweight reference object (doesn't own data)
     */
    class row {
    public:
        typedef smallint                   size_type;
        typedef resultset::difference_type difference_type;

        //@{
        /** @name Field container concept */
        typedef const_field_iterator         const_iterator;
        typedef const_reverse_field_iterator const_reverse_iterator;

        typedef class field    value_type;
        typedef class field    reference;
        typedef const_iterator pointer;
        //@}
        static const size_type npos;

    public:
        resultset::size_type
        row_index() const /**< Index of the row in the result set */
        {
            return row_index_;
        }

        //@{
        /** @name Field container interface */
        size_type size() const; /**< Number of fields */
        /**
         * Is row empty.
         * Actually, shouln'd happen in a non-empty result set.
         * @return
         */
        bool empty() const;

        const_iterator begin() const; /**< Iterator to the beginning of field sequence */
        const_iterator end() const;   /**< Iterator past the field sequence */

        const_reverse_iterator rbegin() const;

        const_reverse_iterator rend() const;
        //@}
        //@{
        /** @name Field access */
        /**
         * Get field by it's index.
         * @param index
         * @return
         */
        reference operator[](size_type index) const;

        /**
         * Get field by it's name
         * @param name
         * @return
         */
        reference operator[](std::string const &name) const;
        //@}

        /**
         * Get the row as a tuple of typed values
         * @param target tuple
         */
        template <typename... T>
        void to(std::tuple<T...> &) const;

        template <typename... T>
        void to(std::tuple<T &...>) const;

        template <typename... T>
        void to(T &...) const;

        template <typename... T>
        void to(::std::initializer_list<::std::string> const &names, ::std::tuple<T...> &) const;

        template <typename... T>
        void to(::std::initializer_list<::std::string> const &names, ::std::tuple<T &...>) const;

        template <typename... T>
        void to(::std::initializer_list<::std::string> const &names, T &...val) const;

        /**
         * @brief Read the whole row as a typed std::tuple, enabling structured bindings.
         *
         * @code
         *   auto [id, name] = row.as<std::tuple<int, std::string>>();
         * @endcode
         *
         * Each element is decoded with `field::as<T>()` (so a NULL in a non-nullable
         * column throws; use std::optional<T> in the tuple to read nullable columns).
         * For a single column use `row[i].as<T>()`.
         */
        template <typename Tuple>
        [[nodiscard]] Tuple
        as() const {
            static_assert(detail::is_tuple<Tuple>::value, "row::as<T>() expects a std::tuple<...>; use row[i].as<T>() for one column");
            Tuple t{};
            to(t);
            return t;
        }

        /**
         * Get the index of field with name.
         * Shortcut to the resultset's method
         * @param name the field name
         * @return if found, index in the range of [0..columns_size). If not found - npos
         */
        resultset::size_type
        index_of_name(std::string const &name) const {
            return result_->index_of_name(name);
        }

    protected:
        friend class resultset;

        /**
         * Construct a row object in a result set.
         * @param res
         * @param idx
         */
        row(result_pointer res, resultset::size_type idx)
            : result_(res)
            , row_index_(idx) {}

        result_pointer       result_;
        resultset::size_type row_index_;
    }; // row
    /**
     * Represents a single field in the result set.
     *
     * This class provides access to field data with type conversion capabilities.
     * Key features:
     * - Type-safe conversion to native C++ types
     * - Support for NULL values
     * - Access to field metadata (name, type, format)
     * - Both static and dynamic type checking
     */
    class field {
    public:
        size_type
        row_index() const /**< @brief Index of owner row */
        {
            return row_index_;
        }

        row::size_type
        field_index() const /**< @brief Index of field in the row */
        {
            return field_index_;
        }

        std::string const &name() const; /**< @brief Name of field */

        field_description const &description() const; /**< @brief Field description */

        bool is_null() const; /**< @brief Is field value null */

        bool empty() const; /**< @brief Is field value empty (not null) */

        /**
         * @brief Zero-copy view of the raw field value bytes on the wire.
         *
         * The bytes are the field's representation in its current format
         * (`description().format_code`): the text encoding for a text column, the
         * binary encoding for a binary column. The view points into the result
         * set's row storage, so it stays valid only while THIS result set is
         * alive. Empty for a NULL or empty field. Use this (or @ref text()) to
         * read a field without the copy `as<T>()` makes.
         */
        [[nodiscard]] std::span<const std::byte> view() const;

        /**
         * @brief Zero-copy std::string_view of the field bytes — no allocation,
         *        valid only while this result set is alive. For a text-format
         *        column this is the value; prefer it over `as<std::string>()` to
         *        read a text column without copying.
         */
        [[nodiscard]] std::string_view text() const;

        /**
         * Parse the value buffer to the type specified by value passed as
         * target. Will throw a value_is_null exception if the field is null and
         * type is not nullable.
         * @tparam T type of target variable
         * @param val Target variable for the field value.
         * @return true if parsing the buffer was a success.
         * @exception tip::db::pg::value_is_null
         */
        template <typename T>
        bool
        to(T &val) const {
            return to_nullable(val, io::traits::is_nullable<T>());
        }

        /**
         * Parse the value buffer to the type specified by value passed as
         * target. std::optional is used as to specify a 'nullable' type
         * concept.
         * @tparam T type of target variable.
         * @param val Target variable for the field value.
         * @return true if parsing the buffer was a success.
         * @exception tip::db::pg::value_is_null
         */
        template <typename T>
        bool
        to(std::optional<T> &val) const {
            if (is_null()) {
                val = std::optional<T>();
                return true;
            } else {
                typename std::decay<T>::type tmp;
                to_impl(tmp, io::traits::has_parser<T, pg::protocol_data_format::Binary>());
                val = std::optional<T>(tmp);
                return true;
            }
            return false;
        }

        /**
         * Cast the field value to the type requested.
         * @tparam T requested data type
         * @return field buffer as requested data type
         * @exception tip::db::pg::value_is_null if the value is null and the
         *     type requested is not 'nullable'.
         */
        template <typename T>
        typename std::decay<T>::type
        as() const {
            using result_type = typename std::decay<T>::type;

            // 1. Check if the value is NULL
            if (is_null()) {
                if constexpr (io::traits::is_nullable<result_type>::value) {
                    result_type val;
                    io::traits::nullable_traits<result_type>::set_null(val);
                    return val;
                } else {
                    throw error::value_is_null(name());
                }
            }

            return as_present<result_type>();
        }

    private:
        // The caller has already checked SQL NULL. Keep the format/OID-aware
        // conversion shared by scalar and optional reads without checking it again.
        template <typename T>
        typename std::decay<T>::type
        as_present() const {
            using result_type = typename std::decay<T>::type;

            // SQL NULL is already decided by the field metadata. Decode a
            // present optional through its contained type so an empty text
            // value stays present and binary numeric conversion still uses
            // the column OID, exactly as as<T>() does without the wrapper.
            if constexpr (detail::ParamUnserializer::is_optional<result_type>::value) {
                using inner_type = typename result_type::value_type;
                return result_type{std::in_place, as_present<inner_type>()};
            }

            // 2. Retrieve the data and format. The converters and the text reader
            //    take std::span<const byte>, so view the row storage in place — no
            //    copy (the old buffer.to_vector() allocated + copied every field).
            //    The span stays valid for the duration of this call (the result set
            //    outlives it); input_iterator_buffer is contiguous.
            field_buffer                buffer    = input_buffer();
            bool                        is_binary = (description().format_code == pg::protocol_data_format::Binary);
            const auto                  sz        = static_cast<std::size_t>(buffer.end() - buffer.begin());
            const std::span<const byte> data =
                sz == 0 ? std::span<const byte>{} : std::span<const byte>(reinterpret_cast<const byte *>(&*buffer.begin()), sz);

            // 3. Use the TypeConverter to convert according to format
            if (is_binary) {
                // A floating value over the BINARY wire must be decoded per the COLUMN's
                // actual type, NOT by blindly reading sizeof(result_type) bytes: a NUMERIC /
                // int8 / temporal / uuid binary value is not IEEE-754, and a plain
                // from_binary<double> read the first 8 bytes as a double -> garbage (the
                // size guard only catches buffers < 8). int and NUMERIC columns convert to
                // the requested float; a column with no numeric meaning fails LOUDLY with a
                // typed error instead of silently returning a corrupt value.
                if constexpr (std::is_floating_point_v<result_type>) {
                    static detail::ParamUnserializer fconv;
                    switch (description().type_oid) {
                        case oid::float4:
                            return static_cast<result_type>(fconv.read_float(data));
                        case oid::float8:
                            return static_cast<result_type>(fconv.read_double(data));
                        case oid::int2:
                            return static_cast<result_type>(fconv.read_smallint(data));
                        case oid::int4:
                            return static_cast<result_type>(fconv.read_integer(data));
                        case oid::int8:
                            return static_cast<result_type>(fconv.read_bigint(data));
                        case oid::numeric: {
                            // NBASE digit-array -> canonical decimal string -> double
                            // (qb::to_number<double> also accepts "NaN"/"Infinity"/
                            // "-Infinity", matching the old std::stod here). The decoded
                            // text is a single canonical number, so parse it STRICTLY;
                            // a value the decoder could not render finite/canonical
                            // fails loud with the module's domain error rather than the
                            // raw std::stod exception.
                            const std::string num    = detail::decode_pg_numeric(data.data(), data.size());
                            const auto        parsed = qb::to_number<double>(num);
                            if (!parsed)
                                throw error::client_error("field '" + name() + "' NUMERIC value '" + num
                                                          + "' could not be decoded as a floating-point number");
                            return static_cast<result_type>(*parsed);
                        }
                        default:
                            throw error::client_error("field '" + name() + "' (type OID "
                                                      + std::to_string(static_cast<int>(description().type_oid))
                                                      + ") is not a numeric/floating-point column; read it via "
                                                        "as<std::string>() or the type matching its column");
                    }
                }
                return detail::TypeConverter<result_type>::from_binary(data);
            } else {
                // Text format: the protocol layer already stripped the per-field
                // length prefix, so the bytes ARE the text value — read them
                // verbatim. (Deliberately NOT read_string(), whose binary-vs-text
                // auto-detection by leading-NUL sniffing would mis-handle a text
                // value that begins with a NUL; the format is known here.)
                // QB Context: static is safe - we are always on a single VirtualCore (mono-thread)
                static detail::ParamUnserializer unserializer;
                std::string                      text_value = unserializer.read_text_string(data);
                return detail::TypeConverter<result_type>::from_text(text_value);
            }
        }

        template <typename T>
        bool
        to_nullable(T &val, std::true_type const &) const {
            typedef io::traits::nullable_traits<T> nullable_traits;

            if (is_null()) {
                nullable_traits::set_null(val);
                return true;
            }
            return to_impl(val, io::traits::has_parser<T, pg::protocol_data_format::Binary>());
        }

        template <typename T>
        bool
        to_nullable(T &val, std::false_type const &) const {
            if (is_null())
                throw error::value_is_null(name());
            return to_impl(val, io::traits::has_parser<T, pg::protocol_data_format::Binary>());
        }

        template <typename T>
        bool
        to_impl(T &val, std::true_type const &) const {
            // as<T>() performs the actual format-aware conversion (binary or
            // text per the field's declared format_code). The previous body
            // read the buffer but never wrote `val`, so field::to(val) /
            // row::to(...) silently left every target unchanged while returning
            // true — an indeterminate read for the caller.
            val = as<T>();
            return true;
        }

        template <typename T>
        bool
        to_impl(T &val, std::false_type const &) const {
            field_description const &fd = description();
            if (fd.format_code == pg::protocol_data_format::Binary) {
                throw error::db_error{"Cannot find pg::protocol_data_format::Binary parser for field " + fd.name};
            }
            val = as<T>();
            return true;
        }

        field_buffer input_buffer() const;

    protected:
        friend class resultset;

        friend class row;

        field(result_pointer res, size_type row, row::size_type col)
            : result_(res)
            , row_index_(row)
            , field_index_(col) {}

        result_pointer result_;
        size_type      row_index_;
        row::size_type field_index_;

    public:
        /// Canonical JSONB text; view lives with backing rows; validates NULL/OID/format/version.
        [[nodiscard]] std::string_view jsonb_text() const;
        /// Owning copy of jsonb_text(), safe after the result is destroyed.
        [[nodiscard]] std::string jsonb_text_copy() const;
    }; // field
    //@}
    //@{
    /** @name Data iterators */
    /**
     * Iterator over the rows in a result set
     */
    class const_row_iterator : public detail::data_iterator<const_row_iterator, row> {
        using base_type = detail::data_iterator<const_row_iterator, row>;

    public:
        /**
         * Create a terminating iterator
         */
        const_row_iterator()
            : base_type(nullptr, npos) {}

        int compare(const_row_iterator const &rhs) const;

        const_row_iterator &advance(difference_type);

        value_type
        operator*() const {
            return result_->operator[](row_index_);
        }

        bool
        valid() const {
            return result_ && row_index_ <= result_->size();
        }

    private:
        friend class resultset;

        const_row_iterator(result_pointer res, resultset::size_type index)
            : base_type(res, index) {}
    }; // const_row_iterator

    /**
     * Iterator over the fields in a data row
     */
    class const_field_iterator : public detail::data_iterator<const_field_iterator, field> {
        using base_type = detail::data_iterator<const_field_iterator, field>;

    public:
        /**
         * Create a terminating iterator
         */
        const_field_iterator()
            : base_type(nullptr, npos, npos) {}

        int compare(const_field_iterator const &rhs) const;

        const_field_iterator &advance(difference_type distance);

        value_type
        operator*() const {
            return result_->operator[](row_index_)[field_index_];
        }
        //@{
        /**
         * The field index is valid when it is equal to the row size
         * for an iterator that is returned by end() function to be valid
         * and movable.
         */
        bool
        valid() const {
            return result_ && row_index_ < result_->size() && field_index_ <= static_cast<std::size_t>(result_->columns_size());
        }

    private:
        friend class row;

        const_field_iterator(result_pointer res, size_type row, size_type col)
            : base_type(res, row, col) {}
    }; // const_field_iterator
    //@}

public:
    //@{
    /** @name Column-related interface */
    row::size_type columns_size() const; /**< Column count */

    row_description_type const &row_description() const;

    /**
     * Get the index of field with name
     * @param name the field name
     * @return if found, index in the range of [0..columns_size). If not found - npos
     */
    size_type index_of_name(std::string const &name) const;

    /**
     * Get the field description of field by it's index.
     * @param col_index field index, must be in range of [0..columns_size)
     * @return constant reference to the field description
     * @throws out_of_range exception
     */
    field_description const &field(size_type col_index) const;

    /**
     * Get the field description of field by it's name.
     * @param name name of the field. must be present in the result set.
     * @return constant reference to the field description
     * @throws out_of_range exception
     */
    field_description const &field(std::string const &name) const;

    /**
     * Get the name of field by it's index
     * @param col_index field index, must be in range of [0..columns_size)
     * @return the name of the field.
     * @throws out_of_range exception
     */
    std::string const &field_name(size_type col_index) const;
    //@}

private:
    friend class row;

    friend class field;

    // Shared ownership so copies are safe and the backing result_impl is freed
    // exactly once. An owning resultset (default ctor / deep_snapshot) holds a
    // real allocation; a borrowing resultset (resultset(result_impl_ptr), used
    // to hand the live row buffer to a synchronous on_success callback) wraps
    // the pointer with a no-op deleter so it neither frees nor extends the
    // borrowed object. Field/row views stay valid for the lifetime of the
    // resultset that vends them.
    typedef const detail::result_impl         *const_result_impl_ptr;
    std::shared_ptr<const detail::result_impl> pimpl_;

    field_buffer at(size_type r, row::size_type c) const;

    bool is_null(size_type r, row::size_type c) const;
}; // resultset

inline resultset::row::difference_type
operator-(resultset::row const &a, resultset::row const &b) {
    static_assert(sizeof(resultset::difference_type) > sizeof(resultset::size_type), "a row ordinal difference must be representable");
    return static_cast<resultset::row::difference_type>(a.row_index()) - static_cast<resultset::row::difference_type>(b.row_index());
}

} // namespace pg
} // namespace qb

// ---------------------------------------------------------------------------
// Template definitions for qb::pg::resultset, merged here from the retired
// resultset.inl (3.0). They stand exactly where the `#include "resultset.inl"`
// that used to occupy this line spliced them, so the preprocessed token stream
// of this header is byte-identical to 2.6 -- which is how the merge was
// verified. Only the merged file's own `#pragma once` and its self-include of
// resultset.h were not carried over; both were no-ops here.
//
// They must follow the class -- they define members of resultset::row -- and are
// left at the tail rather than tucked in just after it so that equality holds.
// A template's body sits at the tail of the header that declares it: 3.0 retired the .inl files.
// ---------------------------------------------------------------------------

#include <qb/utility/type_traits.h>

namespace qb {
namespace pg {

namespace detail {

// Extensions for tuple conversion
namespace resultset_ext {

// Implementation of row to tuple conversion (value tuple)
template <typename Tuple, std::size_t... I>
inline void
row_to_impl(resultset::row const &row, Tuple &t, std::index_sequence<I...>) {
    ((std::get<I>(t) = row[I].template as<typename std::tuple_element<I, Tuple>::type>()), ...);
}

// Implementation for reference tuple. Defined BEFORE the row_to() overload that
// calls it: this overload is found neither by ordinary lookup at the call site
// (it is a dependent call) nor by ADL (it lives in the nested resultset_ext
// namespace, which ADL on std::tuple / resultset::row does not reach), so it
// must be declared before use or the reference-tuple row_to() fails to compile
// when first instantiated (e.g. via row::to(T&...)).
template <typename Tuple, std::size_t... Is>
inline void
row_to_impl(Tuple &t, resultset::row const &row, std::index_sequence<Is...>) {
    ((std::get<Is>(t) = row[Is].template as<std::tuple_element_t<Is, std::remove_reference_t<Tuple>>>()), ...);
}

// Convert row to tuple
template <typename... Ts>
inline void
row_to(resultset::row const &row, std::tuple<Ts...> &t) {
    row_to_impl(row, t, std::index_sequence_for<Ts...>{});
}

// Convert row to reference tuple
template <typename... Ts>
inline void
row_to(resultset::row const &row, std::tuple<Ts &...> t) {
    row_to_impl(t, row, std::index_sequence_for<Ts...>{});
}

// Convert row to multiple parameters
template <typename... Ts>
inline void
row_to_multi(resultset::row const &row, Ts &...args) {
    std::tuple<Ts &...> tuple_refs(args...);
    row_to(row, tuple_refs);
}

} // namespace resultset_ext

template <size_t Index, typename T>
struct nth_field {
    enum { index = Index };
    typedef T type;

    nth_field(resultset::row const &r)
        : row(r) {}

    T
    value() {
        return row[index].template as<T>();
    }

    bool
    to(T &val) {
        return row[index].to(val);
    }

    resultset::row row;
};

template <typename IndexTuple, typename... T>
struct row_data_extractor_base;

template <size_t... Indexes, typename... T>
struct row_data_extractor_base<qb::indexes_tuple<Indexes...>, T...> {
    static constexpr ::std::size_t size = sizeof...(T);

    static void
    get_tuple(resultset::row const &row, std::tuple<T...> &val) {
        resultset_ext::row_to(row, val);
    }

    static void
    get_values(resultset::row const &row, T &...val) {
        resultset_ext::row_to_multi(row, val...);
    }
};

template <typename... T>
struct row_data_extractor : row_data_extractor_base<typename qb::index_builder<sizeof...(T)>::type, T...> {};

template <typename IndexTuple, typename... T>
struct field_by_name_extractor;

template <::std::size_t... Indexes, typename... T>
struct field_by_name_extractor<qb::indexes_tuple<Indexes...>, T...> {
    static constexpr ::std::size_t size = sizeof...(T);

    static void
    get_tuple(resultset::row const &row, ::std::initializer_list<::std::string> const &names, ::std::tuple<T...> &val) {
        if (names.size() < size)
            throw error::db_error{"Not enough names in row data extraction"};
        ::std::tuple<T...> tmp(row[*(names.begin() + Indexes)].template as<T>()...);
        tmp.swap(val);
    }

    static void
    get_values(resultset::row const &row, ::std::initializer_list<::std::string> const &names, T &...val) {
        if (names.size() < size)
            throw error::db_error{"Not enough names in row data extraction"};
        qb::expand{row[*(names.begin() + Indexes)].to(val)...};
    }
};

template <typename... T>
struct row_data_by_name_extractor : field_by_name_extractor<typename qb::index_builder<sizeof...(T)>::type, T...> {};

} // namespace detail

template <typename... T>
void
resultset::row::to(std::tuple<T...> &val) const {
    detail::row_data_extractor<T...>::get_tuple(*this, val);
}

template <typename... T>
void
resultset::row::to(std::tuple<T &...> val) const {
    detail::resultset_ext::row_to(*this, val);
}

template <typename... T>
void
resultset::row::to(T &...val) const {
    detail::row_data_extractor<T...>::get_values(*this, val...);
}

template <typename... T>
void
resultset::row::to(::std::initializer_list<::std::string> const &names, ::std::tuple<T...> &val) const {
    detail::row_data_by_name_extractor<T...>::get_tuple(*this, names, val);
}

template <typename... T>
void
resultset::row::to(::std::initializer_list<::std::string> const &names, ::std::tuple<T &...> val) const {
    std::tuple<T...> non_ref;
    detail::row_data_by_name_extractor<T...>::get_tuple(*this, names, non_ref);
    val = non_ref;
}

template <typename... T>
void
resultset::row::to(::std::initializer_list<::std::string> const &names, T &...val) const {
    detail::row_data_by_name_extractor<T...>::get_values(*this, names, val...);
}

} // namespace pg
} // namespace qb
