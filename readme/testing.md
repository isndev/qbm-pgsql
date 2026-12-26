# Integration testing

> **Audience:** Contributor · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

Build and run the qbm-pgsql test suite under CTest: pure-unit suites run anywhere, while the integration suites need a
reachable PostgreSQL server and skip themselves cleanly when one is absent.

**Prerequisites:** [`../README.md`](../README.md) for the build matrix and `qb_load_modules` wiring; working knowledge
of CTest. — **See also:** [connection.md](./connection.md) (DSN, TLS,
reconnect), [transaction.md](./transaction.md), [queries.md](./queries.md) (LISTEN/NOTIFY).

## Summary

The test tree lives in [`../tests/`](../tests/) and builds one GoogleTest executable per suite. The suites are
executable specification: when this documentation and the code disagree, prefer the test and file a doc bug. Two facts
govern how you run them:

- **Tests are opt-in at configure time.** Nothing under `tests/` is built unless `QB_BUILD_TESTS` is on. The framework
  option defaults to `ON` only when qb is the top-level project; added as a subproject it defaults to `BUILD_TESTING`
  when that is set and to `OFF` otherwise (<!-- src: qb/cmake/qbConfig.cmake:87-98 -->), and the qb-dev super-project forces it
  on at its own root `CMakeLists.txt:38` — named in prose rather than as a `src:` citation, because a
  bare `CMakeLists.txt` token resolves against THIS module and would silently range-check
  `qbm/pgsql/CMakeLists.txt` instead — so a default build already produces the binaries.
- **Integration suites need a live server.** Unit suites and two compile-negative callback checks have no socket, and
  the system suites run with no daemon; the integration suites connect to
  PostgreSQL; each gates its fixture on a successful connect and calls `GTEST_SKIP()` when the server is unreachable, so
  on a machine with no database a suite of which no case ran reads Skipped, by its exit code, rather than failing.

## Concepts

### Unit suites versus integration suites

The split is structural by tier: `unit/` never opens a socket, `system/` exercises the event loop with no
daemon (a connect-to-dead-host timeout), and `integration/` needs a live server.

| Tier        | Suites                                                                                                                                                                                                                                                                              | Server required |
|-------------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|-----------------|
| Unit        | `unserializer-primitives`, `typeconverter-codecs`, `result-format-routing`, `param-serializer-encode`, `typeconverter-{scalar,numeric,temporal,array,json,adversarial}`, `datastructures`, `oid-stream`, `protocol-message-codec`, `identifier-quoting`, `dsn-parse`, `scram-and-cancel`, `prepared-storage-lru`, `prepared-storage-stale`, `module-surface`, `metrics`, `savepoint-command-order`, `callable-ownership`, `program-names` (a program's own `detail`, `internal` and `impl` beside the module's), `begin-text-alloc-failure` (where the test can refuse memory), and two `invalid-{simple,prepared}-execute-callback` compile-negative checks | No |
| System      | `connect-timeout` (dead host), `tls-warning-race` (separate TLS clients), `scram-mitm-refuse` (SCRAM refusal), `cancel-request-wire` (fake backend), `inline-query-order` (inline completion), `adopted-transport` (`connect(dsn, raw_io)` on fake backends, a TLS one with OpenSSL), `prepared-replan-wire` (a stale cached plan re-prepared, on a scripted backend), `auth-exchange` (the authentication against scripted servers: every order their messages may come in, and one that verifies), `handshake-slot-teardown` (a handshake frame destroyed while it waits on its startup slot) and `completion-after-loop` (a completion delivered after the thread's event loop is destroyed), both on a loopback listener that never accepts, `unit-body-ownership` (a unit of work kept and awaited later owns its body, on a root answered by hand), `startup-error` (what a session's end, a refusal and an attempt that fails are told as, on scripted servers), `unsendable-text` (a text that holds a null byte), `callback-owns-connection` (a callback that holds the last reference to its connection), `queued-wake-teardown` (a coroutine destroyed at each step of a query or of a `connect()`), `client-static-exit` (a client of static storage at the program's end), `connect-alloc-failure` and `scram-alloc-failure` (each allocation refused in turn); none needs a daemon | No |
| Integration | `connection-lifecycle`, `queries`, `inline-query`, `prepared-statements`, `transaction-basic`, `transaction-advanced`, `datatypes-roundtrip`, `wire-formats`, `listen-notify`, `coro-api`, `copy-owner`, `await-in-actors` (an `await()` in one or two actors on a core), `errors-sqlstate`, `database-api-extra`, `param-roundtrip`, `resilience`, `reconnect-contract`, `lifecycle-in-query-callback`, and `connection-ssl` (TLS only) | Yes |

The unit suites exercise wire-format encoding and decoding, parameter serialization, type conversion, and
protocol-message framing in isolation — they pass on any host. The integration suites drive a real wire
handshake, prepared statements, transactions, type round-trips, and asynchronous NOTIFY delivery against a server.

<!-- src: qbm/pgsql/tests/CMakeLists.txt:60-119,121-241 -->

### How a missing server is handled

Each integration fixture connects in `SetUp()` and skips when the connect fails. There is no global "is the database
up?" probe; the skip is per fixture.

```cpp
// src: qbm/pgsql/tests/shared/pg_integration_fixture.hpp:190-195
void SetUp() override {
    db_ = std::make_unique<qb::pg::tcp::database>();
    if (!pg_try_connect(*db_))
        QB_PG_DAEMON_UNREACHABLE(*db_, dsn_tcp_string());
}
```

One rule decides what a failed connect is: a connect the network refused -- nothing accepts a TCP connection at the
DSN's address within 2 s, or no socket file is at its path (`pg_network_refused()`) -- says the server is down, and
every test in that suite reports as *skipped* (not failed); every other failed connect is a failure: the server's
error (a wrong password, a missing database, a role's connection limit: it carries the server's fields), or a sound
server the client refuses by its own verdict (`require_auth`, `channel_binding`). A build that cannot answer the
server's authentication (no OpenSSL: neither MD5 nor SCRAM) skips, naming it (`pg_build_cannot_answer()`). The TLS
cases (`connection-ssl`, `listen-notify`'s TLS fixture) skip by configuration: with `QB_PG_SSL_DSN` not set they skip
before any connect, saying so ("the TLS cases are not configured"), never naming a daemon; with it set, only a connect
the network refused skips. Those are the three skips there are. The three workflows that run the suites with a server
set `QB_PG_SSL_DSN` -- this repository's `tests.yml`, the superproject's `qbm-tests.yml` and `windows.yml` --, and so
must a gate that runs them with a server: unset, it would not run the TLS cases. The message carries the DSN and the client's own error (`pg_unreachable()`, `pg_connect_error()`) -- its `down_reason()`
and `error()`, with the SQLSTATE of an error the server sent. A green CTest
run on a host with no database therefore proves only that the unit suites and the build are sound — it does not prove
the integration paths: with `QB_PG_DSN` and `QB_PG_SSL_DSN` both at an address nothing listens on, the suite reads 55
registered, 36 executed, 19 skipped (macOS arm64, a build with OpenSSL). The sentinel marks the whole binary Skipped, a
failing case beside it included, so only the fixtures print it, and only for a daemon the PROCESS never reached:
`pg_try_connect()` notes every DSN a connection reached, and `QB_PG_DAEMON_UNREACHABLE` makes a fixture that cannot
reach one of them a failure with the client's error (the daemon went away mid-binary, or refuses this connection). A second connection that does not connect after the fixture's did is a failure with its own message. A
fixture that derives from `PgIntegrationTest` returns from its own `SetUp` on `IsSkipped() || HasFatalFailure()` after
calling the base's: `FAIL()` returned from the base's `SetUp` alone. A `TearDown` that issues a statement skips it on
the same condition: a base `SetUp` that failed never connected.

### The resource lock

The integration suites share one database at `localhost:5432`, so running them in parallel would let two jobs create and
drop the same temp objects at once. The build serializes them with a CTest resource lock:

```cmake
# src: qbm/pgsql/tests/CMakeLists.txt:39-48
# Every integration suite is registered through qpg_itest, which forwards the lock:
function(qpg_itest NAME RELPATH)
    qb_register_module_test(
            MODULE_NAME pgsql TIER integration TEST_NAME ${NAME}
            # ...
            RESOURCE_LOCK qb_pgsql_integration)
endfunction()
# qb_register_module_test then applies it via
# set_tests_properties(... PROPERTIES RESOURCE_LOCK ...) (src: qb/cmake/qbFunctions.cmake:759-761).
```

`connection-ssl` joins the same lock when it is built. CTest will not run two `qb_pgsql_integration` holders
concurrently, so `ctest -j` stays safe for the module. The lock does not coordinate across separate `ctest` invocations
or across machines — point each runner at its own database, or run them sequentially.

### Test names and binaries

`qb_register_module_test` names each CTest entry and binary
`qbm-pgsql-test-<tier>-<name>` — for example `qbm-pgsql-test-integration-connection-lifecycle`
(<!-- src: qb/cmake/qbFunctions.cmake:1201-1202, qb/cmake/qbFunctions.cmake:1228-1231 -->) — and places the executable in
`${CMAKE_BINARY_DIR}/bin/tests` with that directory as its working
directory (<!-- src: qb/cmake/qbFunctions.cmake:655-656, qb/cmake/qbFunctions.cmake:747-749 -->). Each test carries `tier:<tier>` and
`module:qbm-pgsql` CTest labels plus a per-tier timeout (unit 60 s, integration 300 s)
(<!-- src: qb/cmake/qbFunctions.cmake:389-401, qb/cmake/qbFunctions.cmake:753-758 -->). Each binary runs GoogleTest
from qb's test `main()`, or from one of its own that returns the same (`tests/shared/pg_test_main.h`), so it
accepts the usual `--gtest_filter`, `--gtest_list_tests`, and `--gtest_repeat` flags.

The TLS suites are conditional: `tls-warning-race` and `auth-exchange` have `REQUIRES ssl`, and `connection-ssl`
is registered inside `if (QB_HAS_SSL)` with the same gate. They need what exists only with OpenSSL: the
`qb::pg::tcp::ssl::database` alias, and the SCRAM client (<!-- src: qbm/pgsql/tests/CMakeLists.txt:125,187,239-240 -->).

## Configuring the server

The suites read their connection strings from the environment via [`test_config.hpp`](../tests/shared/test_config.hpp), which
is the single source of truth for the defaults. Set these before running CTest to point every suite at your server.

| Variable            | Role                                                                                                                                                                         | Default                                                   |
|---------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|-----------------------------------------------------------|
| `QB_PG_DSN`         | Primary DSN for `qb::pg::tcp::database`.                                                                                                                                     | `tcp://test:test@localhost:5432[test]`                    |
| `QB_PG_SSL_DSN`     | DSN for `qb::pg::tcp::ssl::database` (only read when `QB_HAS_SSL`). `tcp://` is valid — the client sends a PostgreSQL `SSLRequest` and upgrades when the server answers `S`. | same as `QB_PG_DSN`                                       |
| `QB_PG_INVALID_DSN` | DSN that must *fail* authentication; used by negative connection tests.                                                                                                      | `tcp://test:__qb_invalid_password__@localhost:5432[test]` |

<!-- src: qbm/pgsql/tests/shared/test_config.hpp:33-53 -->

The default fixture is a role `test` with password `test` owning a database `test`. Create that, or override
`QB_PG_DSN`, before expecting the integration suites to do anything but skip.

The DSN grammar (`tcp://user:password@host:port[database]`, plus the TLS alias) is documented
in [connection.md](./connection.md); the test config only wraps it.

### The invalid-auth case

`ConnectionLifecycle.ConnectWithInvalidCredentials` connects with `QB_PG_INVALID_DSN` and asserts the attempt is
*rejected*. If your `pg_hba.conf` uses `trust` for local connections, the wrong password is accepted anyway; the test
detects this and skips rather than fail, but only when you have not set `QB_PG_INVALID_DSN` yourself:

```cpp
// src: qbm/pgsql/tests/integration/connection/connection-lifecycle.cpp:164-173
const bool connected = qb::io::async::run_sync(invalid_db->connect(qb::pg::test::dsn_invalid_auth_string()));

if (connected) {
    if (std::getenv("QB_PG_INVALID_DSN") == nullptr) {
        GTEST_SKIP() << "Server accepted the default wrong-password DSN (likely `trust` "
                        "in pg_hba). Set QB_PG_INVALID_DSN to a DSN that must fail auth.";
    }
    FAIL() << "QB_PG_INVALID_DSN was accepted; it must fail authentication.";
}
ASSERT_FALSE(connected);
```

To exercise the negative path under a `trust` policy, set `QB_PG_INVALID_DSN` to an endpoint that still verifies
passwords (a `md5` or `scram-sha-256` socket with a wrong password).

### The TLS case

`connection-ssl` connects over `QB_PG_SSL_DSN`, and skips by configuration -- the gate is the `ssl_dsn_pinned()` helper
keyed on the `QB_PG_SSL_DSN` environment variable: when it is not set its cases skip before any connect, saying so;
when it is set a failed probe is a hard failure -- the client's own verdict included -- unless the network
refused its address -- no server there: the suite's one rule, a skip (<!-- src: qbm/pgsql/tests/integration/connection/connection-ssl.cpp:56-60,84-97 -->). On a build without OpenSSL the suite is not
compiled at all, so there is nothing to skip.

Every case of `connection-ssl` needs TLS: with `QB_PG_SSL_DSN` not set, or no server serving TLS at it, none runs, and
qb's test main exits with its no-case-ran code -- the entry's `SKIP_RETURN_CODE` --: CTest reports the binary
**Skipped**, never Passed. No printed phrase decides an entry's verdict, in this module: CTest's
`SKIP_REGULAR_EXPRESSION` outranks the exit code, so a binary in which one case printed the phrase read Skipped, a case
that FAILED beside it too. An entry reads Skipped when no case of it ran, Failed when one failed, Passed otherwise.
`listen-notify`'s TLS cases skip with a plain `GTEST_SKIP`: the binary's other cases need a plain PostgreSQL.

## Steps

### Build and run from the super-project

From a configured build tree, build the module's tests and run them through CTest. The exact `bin/tests` path varies
with your generator and build directory.

```bash
# Configure once (QB_BUILD_TESTS is ON by default).
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build

# Run every pgsql suite; -j is safe — the resource lock serializes the
# integration suites onto one database.
ctest --test-dir build -R '^qbm-pgsql-test-' -j --output-on-failure
```

`-R '^qbm-pgsql-test-'` selects exactly the module's suites by their registered prefix. CTest reports each suite as
Passed, Failed, or -- when no case of it ran, the server absent -- Skipped, by qb's no-case-ran exit code: qb's test
`main()` returns it, and so does every `main()` of the module's own, through `tests/shared/pg_test_main.h`, which
requires qb's `qb_test_no_case_ran.h` with no fallback -- the module's tests build against a qb of the same train only.

### Run a single suite or test

Run one suite through CTest, or invoke its binary directly for `--gtest_filter`:

```bash
# One suite via CTest.
ctest --test-dir build -R '^qbm-pgsql-test-integration-coro-api$' --output-on-failure

# One test via the binary (path is generator-dependent).
./build/bin/tests/qbm-pgsql-test-integration-coro-api --gtest_filter='*WithTransaction*'
```

### Run only the unit suites

To validate encoding and protocol framing on a host with no database, select the no-server suites:

```bash
ctest --test-dir build -R '^qbm-pgsql-test-unit-' --output-on-failure
```

## What is covered

Use the suites as a feature map: grep a behavior, read the matching test, then build against the pattern it
demonstrates.

| Topic                                                             | Start with                                                                                              |
|-------------------------------------------------------------------|---------------------------------------------------------------------------------------------------------|
| Connect, reconnect, DSN, invalid auth                             | `integration/connection/connection-lifecycle.cpp`, `unit/dsn/dsn-parse.cpp`                             |
| Connect timeout                                                   | `system/connection/connect-timeout.cpp`                                                                 |
| TLS upgrade and SSL handshake                                     | `integration/connection/connection-ssl.cpp` (built only with `QB_HAS_SSL`)                             |
| Coroutines, `with_transaction`, savepoints, `run_sync`            | `integration/api/coro-api.cpp`                                                                          |
| Callback `begin` / `then` / `error`, nested savepoints, `await()` | `integration/transaction/transaction-basic.cpp`                                                        |
| Which `await()` reports a refusal, from an actor's handlers and ticks | `integration/api/await-in-actors.cpp`                                                               |
| Timeouts (`set_timeout`), constraints, cursors, advanced SQL      | `integration/transaction/transaction-advanced.cpp`                                                     |
| LISTEN / NOTIFY, consumer, pump ordering                          | `integration/notify/listen-notify.cpp`                                                                 |
| Prepared-statement LRU, eviction, large results                   | `integration/prepared/prepared-statements.cpp`, `unit/prepared/prepared-storage-lru.cpp`               |
| Type round-trips, including `qb::wall_time` (`timestamptz`)       | `unit/types/typeconverter-*.cpp` (unit), `integration/datatypes/datatypes-roundtrip.cpp` (live)        |
| COPY edges, binary columns, end-to-end protocol                   | `integration/protocol/wire-formats.cpp`, `unit/protocol/protocol-message-codec.cpp`                    |
| Simple/prepared `execute` / `query`, parameter binding            | `integration/query/queries-execution.cpp`, `integration/api/database-api-extra.cpp`                    |
| Parameter serialization and parsing (wire units)                  | `unit/serialization/param-serializer-encode.cpp`, `integration/serialization/param-roundtrip.cpp`, `unit/wire/unserializer-primitives.cpp` |
| `Reply<T>`, `db_error`, SQLSTATE, `value_is_null`                 | `integration/errors/errors-sqlstate.cpp`                                                               |

## Pitfalls

- **A green CTest run can mean "all skipped."** On a host without a database, every integration suite passes by
  skipping. Read the CTest summary for the skipped count, or run with `--output-on-failure` and look for `SKIPPED`,
  before claiming the integration paths are covered. Only the unit suites and the build are validated in that case.
- **Do not run two database-backed runners against one server.** The resource lock serializes suites *within a
  single `ctest` invocation*, not across invocations or machines. Two `ctest` processes pointed at the same
  `localhost:5432` will collide on temp objects. Give each runner its own database.
- **`trust` in `pg_hba.conf` hides the negative-auth test.** With `trust`, the wrong-password test silently skips. Set
  `QB_PG_INVALID_DSN` to a password-verifying endpoint to keep that assertion live.
- **The default DSN expects a specific fixture.** Role `test` / password `test` / database `test`. If that does not
  exist, set `QB_PG_DSN`; otherwise the integration suites do nothing but skip.
- **The SSL suite needs OpenSSL at build time.** Without `QB_HAS_SSL` there is no `connection-ssl` binary and no
  `qb::pg::tcp::ssl::database` alias to test. Configuring `QB_PG_SSL_DSN` has no effect on a cleartext build.

## See also

- [connection.md](./connection.md) — DSN grammar, TLS, `disconnect` / `prepare_reconnect`.
- [transaction.md](./transaction.md) — `begin` / `commit` / `rollback`, `set_timeout`, `with_transaction`.
- [queries.md](./queries.md) — `execute` / `query` / `prepare`, LISTEN / NOTIFY.
- [`../README.md`](../README.md) — module positioning, build matrix, and `qb_load_modules` wiring.
- [`../tests/shared/test_config.hpp`](../tests/shared/test_config.hpp) — the authoritative DSN defaults; grep it when adding a suite
  or environment variable.
