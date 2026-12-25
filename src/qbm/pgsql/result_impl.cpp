/**
 * @file result_impl.cpp
 * @brief Implementation of PostgreSQL result set internal handling
 *
 * This file contains the implementation of the result_impl class defined in
 * result_impl.h. It provides the low-level data access and manipulation functionality
 * used by the resultset class to handle PostgreSQL query results.
 *
 * Implementation details include:
 * - Row and field data access
 * - NULL value detection
 * - Buffer management for field values
 * - Row bounds checking
 *
 * @see result_impl.h
 * @see resultset.h
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include "./result_impl.h"
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <qb/system/parse.h>

namespace qb {
namespace pg {
namespace detail {

/**
 * Stores the command tag and parses the trailing rows-affected count
 * @param tag CommandComplete tag string from the server
 */
void
result_impl::set_command_tag(std::string tag) {
    command_tag_ = std::move(tag);
    // Parse the last whitespace-delimited token as the row count.
    const auto pos = command_tag_.rfind(' ');
    if (pos != std::string::npos) {
        // The trailing token is an exact whole integer (no surrounding
        // whitespace by construction); a non-numeric/out-of-range tag
        // (e.g. "BEGIN") best-effort defaults to 0, as the old catch did.
        rows_affected_ = qb::to_number<long long>(command_tag_.substr(pos + 1)).value_or(0);
    }
}

/**
 * Returns the number of rows in the result set
 * @return Row count
 */
size_t
result_impl::size() const {
    return rows_.size();
}

/**
 * Checks if the result set contains any rows
 * @return true if the result set is empty, false otherwise
 */
bool
result_impl::empty() const {
    return rows_.empty();
}

std::shared_ptr<result_impl const>
result_impl::snapshot() const {
    auto copy              = std::make_shared<result_impl>();
    copy->row_description_ = row_description_;
    copy->command_tag_     = command_tag_;
    copy->rows_affected_   = rows_affected_;
    copy->rows_.reserve(rows_.size());
    for (auto const &row : rows_) {
        auto &made    = copy->rows_.emplace_back();
        made.offsets  = row.offsets;
        made.data     = row.data;
        made.null_map = row.null_map;
    }
    return copy;
}

/**
 * Validates that a row index is within bounds
 * @param row The row index to check
 * @throws std::out_of_range if the row index is outside valid range
 */
void
result_impl::check_row_index(uinteger row) const {
    if (row >= rows_.size()) {
        std::ostringstream out;
        out << "Row index " << row << " is out of bounds [0.." << rows_.size() << ")";
        throw std::out_of_range(out.str().c_str());
    }
}

/**
 * Retrieves the field data at the specified row and column
 * @param row The row index
 * @param col The column index
 * @return Field buffer containing the field data
 * @throws std::out_of_range if the row index is invalid
 */
field_buffer
result_impl::at(uinteger row, usmallint col) const {
    check_row_index(row);
    row_data const &rd = rows_[row];
    return rd.field_data(col);
}

/**
 * Checks if the field at the specified position is NULL
 * @param row The row index
 * @param col The column index
 * @return true if the field is NULL, false otherwise
 * @throws std::out_of_range if the row index is invalid
 */
bool
result_impl::is_null(uinteger row, usmallint col) const {
    check_row_index(row);
    row_data const &rd = rows_[row];
    return rd.is_null(col);
}

/**
 * Gets the buffer boundaries for a field value
 * @param row The row index
 * @param col The column index
 * @return Buffer boundaries for the specified field
 * @throws std::out_of_range if the row index is invalid
 */
row_data::data_buffer_bounds
result_impl::buffer_bounds(uinteger row, usmallint col) const {
    check_row_index(row);
    row_data const &rd = rows_[row];
    return rd.field_buffer_bounds(col);
}

/**
 * @brief Build the name-to-index cache for O(1) lookups
 *
 * Populates the name_cache_ map on first call. Subsequent lookups
 * use the cache for average O(1) access instead of O(n) linear search.
 */
void
result_impl::build_name_cache() const {
    if (name_cache_built_) {
        return;
    }
    name_cache_.reserve(row_description_.size() * 2); // Load factor ~0.5
    // Loop in size_t and narrow at the store, not the other way round: `usmallint i` against a
    // size_t bound is a comparison with a wider type, and a description of 65536+ fields would
    // wrap `i` into an infinite loop. PostgreSQL caps a row at ~1600 columns, so the narrowing
    // cast below is always in range -- the loop index is where the width has to be honest.
    for (std::size_t i = 0; i < row_description_.size(); ++i) {
        name_cache_[row_description_[i].name] = static_cast<usmallint>(i);
    }
    name_cache_built_ = true;
}

/**
 * @brief Get column index by field name (O(1) with cache)
 *
 * Uses a lazily-built hash map for O(1) average lookup time.
 * Falls back to linear search only if cache is not yet built.
 *
 * @param name Field name to look up
 * @return Column index, or npos (-1) if not found
 */
usmallint
result_impl::column_index_of(const std::string &name) const {
    // OPTIMIZED: O(1) lookup with hash map vs O(n) linear search (P0-11 fix)
    build_name_cache();
    auto it = name_cache_.find(name);
    if (it != name_cache_.end()) {
        return it->second;
    }
    return static_cast<usmallint>(-1); // npos
}

} /* namespace detail */
} /* namespace pg */
} /* namespace qb */
