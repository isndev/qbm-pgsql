/**
 * @file field_reader_integration.cpp
 * @brief Field reader integration module
 *
 * This file provides the implementation of the field reader integration components
 * that connect the PostgreSQL binary field reader with the rest of the library.
 * It initializes the static components required for field reading operations.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include "./field_reader.h"

namespace qb::pg::detail {

// Static member definition
ParamUnserializer FieldReader::unserializer;

/**
 * @brief Initializes the field reader module
 *
 * This function is called during the initialization of the PostgreSQL module
 * to set up the field reader components. It ensures that the unserializer
 * is properly configured before any field reading operations take place.
 *
 * FieldReader::unserializer has static storage duration.
 * Its definition above supplies the shared instance used by
 * the scalar overloads in field_reader.cpp.
 */
void
initialize_field_reader() {
    // The static object needs no explicit setup.
}

} // namespace qb::pg::detail