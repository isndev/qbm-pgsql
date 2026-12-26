/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *         http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 *         limitations under the License.
 */

/**
 * @file qbm/pgsql/tests/unit/misc/program-names.cpp
 * @brief A program's own `detail`, `internal` and `impl` stay its own beside the module's namespaces (Huly QB-1284).
 *
 * A program names its internals as everybody does and opens the module's namespaces with `using namespace`. A namespace of
 * that name added inside one of them makes the program's own ambiguous, and stops its build: the module adds none to a
 * namespace that a release already had. The case is the compilation of this file.
 *
 * `qb::pg` had a `detail` before this rule: a program that opens it writes `::detail`, as below.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */

#include <gtest/gtest.h>
#include <qbm/pgsql/pgsql.h>
#include <qbm/pgsql/metrics.h>

namespace detail {
struct program_probe {
    int value = 1;
};
} // namespace detail
namespace internal {
struct program_probe {
    int value = 2;
};
} // namespace internal
namespace impl {
struct program_probe {
    int value = 3;
};
} // namespace impl

namespace program_names_test {

int
beside_the_errors() {
    using namespace qb::pg::error;
    const db_error none{""};
    return none.severity.empty() ? detail::program_probe{}.value + internal::program_probe{}.value + impl::program_probe{}.value : 0;
}

int
beside_the_states() {
    using namespace qb::pg::sqlstate;
    return detail::program_probe{}.value + internal::program_probe{}.value + impl::program_probe{}.value;
}

int
beside_the_traits() {
    using namespace qb::pg::io::traits;
    return detail::program_probe{}.value + internal::program_probe{}.value + impl::program_probe{}.value;
}

int
beside_the_module() {
    using namespace qb::pg;
    return ::detail::program_probe{}.value + internal::program_probe{}.value + impl::program_probe{}.value;
}

} // namespace program_names_test

TEST(ProgramNames, AProgramsOwnInternalNamespacesStayItsOwn) {
    using namespace program_names_test;
    EXPECT_EQ(beside_the_errors(), 6);
    EXPECT_EQ(beside_the_states(), 6);
    EXPECT_EQ(beside_the_traits(), 6);
    EXPECT_EQ(beside_the_module(), 6);
}
