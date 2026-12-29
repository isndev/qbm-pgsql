<!-- Verified-against: qbm-pgsql @ qb 3.3.0 (C++20 default, C++23 supported) -->

# Contributing to qbm-pgsql

qbm-pgsql is a module of the qb actor framework. General contribution guidelines — branch and pull-request
flow, code style (`.clang-format` / `.clang-tidy`), the Developer Certificate of Origin sign-off, and the
Code of Conduct — follow the framework's [CONTRIBUTING guide](https://github.com/isndev/qb/blob/main/CONTRIBUTING.md). Security
vulnerabilities must not be filed as public issues; see [SECURITY.md](./SECURITY.md).

This document covers what is specific to building and testing the module.

## Build and test

qbm-pgsql is built through the qb module loader, not on its own. From a project that embeds qb:

```cmake
add_subdirectory(qb)
qb_load_modules("${CMAKE_CURRENT_SOURCE_DIR}/qbm")
target_link_libraries(your_target PRIVATE qbm::pgsql)
```

From this repository's root, use the [test build](.github/ci/README.md) with a matching qb source
checkout at `../qb`. The driver enables tests for both projects.

```bash
cmake -S .github/ci/superbuild -B build -DCMAKE_BUILD_TYPE=Release -DQBM_CI_QB_DIR="$PWD/../qb" -DQBM_CI_MODULE_DIR="$PWD"
cmake --build build --parallel
ctest --test-dir build --output-on-failure -R qbm-pgsql
```

Integration tests need a reachable PostgreSQL server; they skip when one is not configured. Provide
connection details through the environment the tests document, and add a test for any new behavior. Exercise
both the success and the malformed-input paths when your change touches wire-protocol decoding.

## Conventions

Use the `qb::pg` namespace and include the module's umbrella header (the CMake link target is
`qbm::pgsql`, but the C++ namespace is `qb::pg`). Express time with the
`qb::duration` / `qb::wall_time` vocabulary: connect, statement, and transaction timeouts are
`qb::duration`, and `timestamptz` values are `qb::wall_time`. PostgreSQL encodes timestamps
as microseconds since 2000-01-01. Keep that representation inside the wire protocol.

Use the current types throughout. `qb::Timestamp` and `qb::Duration` were removed.
