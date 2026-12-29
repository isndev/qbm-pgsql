//
// qb - C++ Actor Framework
// Copyright (c) 2011-2026 qb - isndev (cpp.actor). All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//         http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
//         limitations under the License.
//

#include <qbm/pgsql/pgsql.h>

#if !defined(DEBUG) || DEBUG != 1
#error Module headers must preserve DEBUG=1
#endif

namespace pgsql_debug_macro_test {
void
log_message() {
    QB_LOG_DEBUG("module consumer");
}
} // namespace pgsql_debug_macro_test
