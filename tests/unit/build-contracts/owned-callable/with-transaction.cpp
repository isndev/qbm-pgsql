/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

#include <functional>
#include <qbm/pgsql/pgsql.h>

namespace with_transaction_contract {
struct callback {
    int calls = 0;
    qb::io::async::task<int>
    operator()(qb::pg::transaction &) {
        co_return ++calls;
    }
};

/// Instantiate the public call without opening a connection.
[[maybe_unused]] inline void
submit(qb::pg::transaction &tr, callback &name) {
#ifdef QB_CONTRACT_CONTROL
    (void) qb::pg::with_transaction(tr, std::ref(name));
#else
    (void) qb::pg::with_transaction(tr, name);
#endif
}
} // namespace with_transaction_contract

int
main() {
    return 0;
}
