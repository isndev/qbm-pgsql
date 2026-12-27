/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

#include <functional>
#include <qbm/pgsql/pgsql.h>

namespace execute_no_copy_contract {
// A refused name must produce only the ownership diagnostic, even when the member's copy would also fail.
struct callback {
    callback()                 = default;
    callback(callback const &) = delete;
    callback(callback &&)      = default;
    void
    operator()(qb::pg::transaction &) const {}
};

/// Instantiate the public call without opening a connection.
[[maybe_unused]] inline void
submit(qb::pg::transaction &tr, callback &name) {
#ifdef QB_CONTRACT_CONTROL
    tr.execute("SELECT 1", std::ref(name));
#else
    tr.execute("SELECT 1", name);
#endif
}
} // namespace execute_no_copy_contract

int
main() {
    return 0;
}
