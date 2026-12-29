#
# qb - C++ Actor Framework
# Copyright (c) 2011-2026 qb - isndev (cpp.actor). All rights reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#         http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
#         limitations under the License.
#
# -----------------------------------------------------------------------------
# qbm-pgsql tiered test suite (unit / system / integration / benchmark).
#   unit/        pure logic, daemon-free, parallel-safe (no RESOURCE_LOCK)
#   system/      in-process event loop, no daemon (connect-to-dead-host timeout)
#   integration/ needs live postgres:5432 — REQUIRES live (skip-not-fail), shares
#                the qb_pgsql_integration RESOURCE_LOCK (serialized against the DB)
#   benchmark/   google-benchmark; the wire benches are daemon-free
# Includes resolve "../pgsql.h" / "../../shared/*.hpp" via INCLUDES=tests dir.
# -----------------------------------------------------------------------------

# unit / system: tier + module labels, INCLUDES tests dir, optional REQUIRES, no lock.
function(qpg_test TIER NAME RELPATH)
    cmake_parse_arguments(T "" "" "REQUIRES;EXTRA_LABELS" ${ARGN})
    qb_register_module_test(
            MODULE_NAME pgsql TIER ${TIER} TEST_NAME ${NAME}
            SOURCES ${RELPATH}
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            LABELS module:qbm-pgsql tier:${TIER} ${T_EXTRA_LABELS}
            REQUIRES ${T_REQUIRES})
endfunction()

# integration: as qpg_test + RESOURCE_LOCK qb_pgsql_integration + REQUIRES live.
function(qpg_itest NAME RELPATH)
    cmake_parse_arguments(T "" "" "REQUIRES;EXTRA_LABELS" ${ARGN})
    qb_register_module_test(
            MODULE_NAME pgsql TIER integration TEST_NAME ${NAME}
            SOURCES ${RELPATH}
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            LABELS module:qbm-pgsql tier:integration ${T_EXTRA_LABELS}
            REQUIRES live ${T_REQUIRES}
            RESOURCE_LOCK qb_pgsql_integration)
endfunction()

function(qpg_bench NAME RELPATH)
    cmake_parse_arguments(B "" "" "REQUIRES;EXTRA_LABELS" ${ARGN})
    qb_register_module_benchmark(
            MODULE_NAME pgsql BENCH_NAME ${NAME}
            SOURCES ${RELPATH}
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            LABELS module:qbm-pgsql bench ${B_EXTRA_LABELS}
            REQUIRES ${B_REQUIRES})
endfunction()

# -----------------------------------------------------------------------------
# UNIT — pure logic, parallel-safe
# -----------------------------------------------------------------------------
qpg_test(unit unserializer-primitives unit/wire/unserializer-primitives.cpp EXTRA_LABELS wire)
qpg_test(unit typeconverter-codecs unit/wire/typeconverter-codecs.cpp EXTRA_LABELS wire)
qpg_test(unit result-format-routing unit/wire/result-format-routing.cpp EXTRA_LABELS wire)
qpg_test(unit param-serializer-encode unit/serialization/param-serializer-encode.cpp EXTRA_LABELS wire)
qpg_test(unit typeconverter-scalar unit/types/typeconverter-scalar.cpp EXTRA_LABELS types)
qpg_test(unit typeconverter-numeric unit/types/typeconverter-numeric.cpp EXTRA_LABELS types)
qpg_test(unit typeconverter-temporal unit/types/typeconverter-temporal.cpp EXTRA_LABELS types)
qpg_test(unit typeconverter-array unit/types/typeconverter-array.cpp EXTRA_LABELS types)
qpg_test(unit typeconverter-json unit/types/typeconverter-json.cpp EXTRA_LABELS types)
qpg_test(unit typeconverter-adversarial unit/types/typeconverter-adversarial.cpp EXTRA_LABELS types)
qpg_test(unit datastructures unit/types/datastructures.cpp EXTRA_LABELS types)
qpg_test(unit oid-stream unit/types/oid-stream.cpp EXTRA_LABELS types)
qpg_test(unit protocol-message-codec unit/protocol/protocol-message-codec.cpp EXTRA_LABELS protocol)
qpg_test(unit identifier-quoting unit/protocol/identifier-quoting.cpp EXTRA_LABELS protocol security)
qpg_test(unit dsn-parse unit/dsn/dsn-parse.cpp EXTRA_LABELS dsn)
qpg_test(unit scram-and-cancel unit/auth/scram-and-cancel.cpp EXTRA_LABELS auth)
# These replace the global allocation functions (prepared-storage-lru fails one allocation of a cache call): not under
# clang's Thread-, Memory- or DataFlowSanitizer off Apple, nor its LeakSanitizer alone, whose runtimes -- static
# archives -- define every form strong, each replaced one a duplicate definition at the link (Huly QB-1283;
# the gate of qb and qbm-http).
if (NOT (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT APPLE
         AND (QB_SANITIZE MATCHES "thread|memory|dataflow" OR (QB_SANITIZE MATCHES "leak" AND NOT QB_SANITIZE MATCHES "address"))))
    qpg_test(unit prepared-storage-lru unit/prepared/prepared-storage-lru.cpp EXTRA_LABELS prepared)
    # The same replacement: the text of a BEGIN is whole or refused (Huly QB-1284).
    qpg_test(unit begin-text-alloc-failure unit/transaction/begin-text-alloc-failure.cpp)
    # The last step of SCRAM, each of the client's allocations refused: never a refusal of the server.
    qpg_test(system scram-alloc-failure system/auth/scram-alloc-failure.cpp REQUIRES ssl EXTRA_LABELS auth)
    # Each allocation of a connection refused in turn: whoever waits for it is answered, and the next one goes through.
    qpg_test(system connect-alloc-failure system/connection/connect-alloc-failure.cpp)
endif ()
qpg_test(unit prepared-storage-stale unit/prepared/prepared-storage-stale.cpp EXTRA_LABELS prepared)
qpg_test(unit module-surface unit/misc/module-surface.cpp)
qpg_test(unit program-names unit/misc/program-names.cpp)
qpg_test(unit metrics unit/metrics/metrics.cpp EXTRA_LABELS metrics)
qpg_test(unit savepoint-command-order unit/transaction/savepoint-command-order.cpp)
# Every callback form, answered by hand, and the two public calls that must refuse a name whose call changes it.
qpg_test(unit callable-ownership unit/transaction/callable-ownership.cpp)
foreach (call IN ITEMS execute with-transaction)
    qb_add_build_contract(MODULE qbm-pgsql NAME ${call}-name-that-changes
            SOURCE unit/build-contracts/owned-callable/${call}.cpp
            LINK qbm-pgsql CONTROL_DEFINITION QB_CONTRACT_CONTROL
            MESSAGE "a call may change this one, the copy and not your object: give std::ref.name.")
endforeach ()
qb_add_build_contract(MODULE qbm-pgsql NAME execute-no-copy
        SOURCE unit/build-contracts/owned-callable/execute-no-copy.cpp
        LINK qbm-pgsql CONTROL_DEFINITION QB_CONTRACT_CONTROL
        MESSAGE "this one does not copy: give std::move.name. to hand it over, or std::ref.name.")

# Each deliberately invalid execute form is compiled by CTest in the module's normal
# build context. A failure only counts when the intended callback diagnostic appears.
foreach(_kind IN ITEMS simple prepared)
    set(_target qbm-pgsql-compile-invalid-${_kind}-execute)
    add_library(${_target} OBJECT EXCLUDE_FROM_ALL negative/execute-callback-signatures.cpp)
    target_link_libraries(${_target} PRIVATE qbm-pgsql)
    if(_kind STREQUAL "prepared")
        target_compile_definitions(${_target} PRIVATE QBM_PGSQL_NEGATIVE_PREPARED=1)
    endif()
    add_test(NAME qbm-pgsql-test-unit-invalid-${_kind}-execute-callback
             COMMAND ${CMAKE_COMMAND}
                     -DQBM_NEGATIVE_BUILD_DIR=${CMAKE_BINARY_DIR}
                     -DQBM_NEGATIVE_TARGET=${_target}
                     -DQBM_NEGATIVE_CONFIG=$<CONFIG>
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/negative/check-execute-callback.cmake)
    set_tests_properties(qbm-pgsql-test-unit-invalid-${_kind}-execute-callback PROPERTIES
                         LABELS "tier:unit;module:qbm-pgsql;compile-negative" RUN_SERIAL TRUE TIMEOUT 120)
endforeach()

# -----------------------------------------------------------------------------
# SYSTEM — no daemon (network-timing dependent → slow)
# -----------------------------------------------------------------------------
qpg_test(system connect-timeout system/connection/connect-timeout.cpp EXTRA_LABELS slow)
qpg_test(system tls-warning-race system/connection/tls-warning-race.cpp REQUIRES ssl EXTRA_LABELS connection)
qpg_test(system scram-mitm-refuse system/auth/scram-mitm-refuse.cpp EXTRA_LABELS auth)
# The out-of-band CancelRequest on the wire, cancel_async() next to cancel(), against a fake backend that hands out
# the BackendKeyData and reads the second connection (Huly QB-113). No daemon.
qpg_test(system cancel-request-wire system/connection/cancel-request-wire.cpp EXTRA_LABELS connection)
if (QB_HAS_SSL AND TARGET qbm-pgsql-test-system-cancel-request-wire)
    # Reuse qb's TLS resources and teardown rendezvous without assuming checkout layout.
    target_include_directories(qbm-pgsql-test-system-cancel-request-wire PRIVATE "${QB_ROOT_DIR}/tests/io/shared")
endif ()
qpg_test(system inline-query-order system/query/inline-query-order.cpp EXTRA_LABELS protocol coroutine)
# A callback, a hook, a sink that holds the last reference to its connection ends after it, and nothing of the connection is
# read again (Huly QB-1351), against a fake backend. No daemon.
qpg_test(system callback-owns-connection system/connection/callback-owns-connection.cpp EXTRA_LABELS connection coroutine)
# A unit of work kept and awaited later owns its body, by both overloads of with_transaction (Huly QB-1284): on a root
# with no server, its BEGIN, its body's statement and its COMMIT answered by hand. No daemon, no socket.
qpg_test(system unit-body-ownership system/transaction/unit-body-ownership.cpp EXTRA_LABELS coroutine)
# A statement whose cached plan went stale (0A000 from RevalidateCachedQuery) is re-prepared, and its execution retried
# once outside a block, against a fake backend that scripts every edge (Huly QB-114). No daemon.
qpg_test(system prepared-replan-wire system/query/prepared-replan-wire.cpp EXTRA_LABELS protocol)
# A text that holds a null byte, where the protocol ends a text with one, fails its own operation before anything of it is
# sent: a query, a statement and its name, a savepoint's name, a channel and a payload, a stream's and a COPY's statement,
# the texts of the startup (Huly QB-1284). No daemon.
qpg_test(system unsendable-text system/query/unsendable-text.cpp EXTRA_LABELS protocol)
# connect(dsn, raw_io) runs the handshake on the transport it is given, against a fake backend (Huly QB-1096), under
# the options given with it: judged at the call, installed when the adoption begins (Huly QB-1284).
qpg_test(system adopted-transport system/connection/adopted-transport.cpp EXTRA_LABELS connection)
if (QB_HAS_SSL AND TARGET qbm-pgsql-test-system-adopted-transport)
    # The TLS case reuses qb's test certificate (ssl_fixtures.h).
    target_include_directories(qbm-pgsql-test-system-adopted-transport PRIVATE "${QB_ROOT_DIR}/tests/io/shared")
endif ()
# A handshake frame destroyed while it waits on its startup slot takes its handle back out of the slot, and a wake
# delivered after the thread's loop is destroyed is dropped (Huly QB-1246); a loopback listener that never accepts
# holds the connections mid-handshake. No daemon.
qpg_test(system handshake-slot-teardown system/connection/handshake-slot-teardown.cpp EXTRA_LABELS connection coroutine)
# SYSTEM -- a coroutine of the program's own type destroyed at any step of a query or of a connect(), its wake queued included
# (Huly QB-1292). The steps are driven by qb's qb_test_queued_wake.h. No daemon.
qpg_test(system queued-wake-teardown system/connection/queued-wake-teardown.cpp EXTRA_LABELS connection coroutine)
if (TARGET qbm-pgsql-test-system-queued-wake-teardown)
    target_include_directories(qbm-pgsql-test-system-queued-wake-teardown PRIVATE "${QB_ROOT_DIR}/tests/shared")
endif ()
# The server's error that ended a session (a FATAL after AuthenticationOk, of a handshake or of a ready session, a failed
# LISTEN replay) is the connection's error through the link's loss and in a spent run's; any other loss reads as the
# loss, and every attempt ends with an error of its own (an authentication the client does not implement: a refusal)
# (Huly QB-1283); a fake backend plays the server, one scripted connection after another, on a thread. No daemon.
qpg_test(system startup-error system/connection/startup-error.cpp EXTRA_LABELS connection coroutine)
# Its timeout follows its build: twice the binary's measured run plus three waits that reach their bound -- a wait is
# 5 s times the factor of the binary's sanitizer (1, 8, 10: `kAnswerWait`) --, so such a wait ends in the case's
# verdict, never in ctest's end of the binary. Measured whole: Debug 176 s (MSVC) and 190 s (clang-cl) on Windows, the
# whole suite at ctest -j4; AddressSanitizer 96 s in Debug (arm64 macOS, at -j5); ThreadSanitizer is taken at one and a
# half times that, the ratio of the two when both were measured (Huly QB-1283, QB-1356).
if (TEST qbm-pgsql-test-system-startup-error)
    if (QB_SANITIZE MATCHES "thread")
        set_tests_properties(qbm-pgsql-test-system-startup-error PROPERTIES TIMEOUT 440)
    elseif (QB_SANITIZE MATCHES "address")
        set_tests_properties(qbm-pgsql-test-system-startup-error PROPERTIES TIMEOUT 320)
    else ()
        set_tests_properties(qbm-pgsql-test-system-startup-error PROPERTIES TIMEOUT 400)
    endif ()
endif ()
qpg_test(system completion-after-loop system/connection/completion-after-loop.cpp EXTRA_LABELS connection coroutine)
# The authentication against scripted servers: every order and form their messages may come in, against every cell of the
# link, channel_binding and require_auth, and a server that completes the exchange, across links (Huly QB-1286). The
# matrix's thousands of connections take longer than the system tier's default. No daemon.
qpg_test(system auth-exchange system/connection/auth-exchange.cpp REQUIRES ssl EXTRA_LABELS connection coroutine)
if (TEST qbm-pgsql-test-system-auth-exchange)
    set_tests_properties(qbm-pgsql-test-system-auth-exchange PROPERTIES TIMEOUT 1200)
endif ()
# A Database with static storage -- destroyed after the main thread's event loop -- ends cleanly at process exit, one
# child process per state, against a scripted backend (Huly QB-1246). The relay and the judge's tools are qb's
# (static_exit_support.h). No daemon.
qpg_test(system client-static-exit system/connection/client-static-exit.cpp EXTRA_LABELS connection coroutine)
if (TARGET qbm-pgsql-test-system-client-static-exit)
    target_include_directories(qbm-pgsql-test-system-client-static-exit PRIVATE "${QB_ROOT_DIR}/tests/io/shared")
endif ()
# The same cases with the relay in front of the live PostgreSQL (QB_PG_DSN) instead of the scripted backend. Only in
# a build with OpenSSL: without it the module answers neither MD5 nor SCRAM, the daemon of the gate serves nothing,
# and the release gate holds the skips of that build to an exact list (dev/agent/release-gate.sh). The scripted
# copy above is that build's witness.
if (QB_HAS_SSL)
    qb_register_module_test(
            MODULE_NAME pgsql TIER integration TEST_NAME client-static-exit
            SOURCES system/connection/client-static-exit.cpp
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            DEFINES QB_STATIC_EXIT_DAEMON=1
            LABELS module:qbm-pgsql tier:integration connection coroutine
            REQUIRES live
            RESOURCE_LOCK qb_pgsql_integration)
    if (TARGET qbm-pgsql-test-integration-client-static-exit)
        target_include_directories(qbm-pgsql-test-integration-client-static-exit PRIVATE "${QB_ROOT_DIR}/tests/io/shared")
    endif ()
endif ()

# -----------------------------------------------------------------------------
# INTEGRATION — live postgres:5432 (REQUIRES live, RESOURCE_LOCK)
# -----------------------------------------------------------------------------
qpg_itest(connection-lifecycle integration/connection/connection-lifecycle.cpp)
qpg_itest(queries integration/query/queries-execution.cpp REQUIRES coroutine)
qpg_itest(inline-query integration/query/inline-query.cpp REQUIRES coroutine)
qpg_itest(prepared-statements integration/prepared/prepared-statements.cpp REQUIRES coroutine)
qpg_itest(transaction-basic integration/transaction/transaction-basic.cpp REQUIRES coroutine)
qpg_itest(transaction-advanced integration/transaction/transaction-advanced.cpp)
qpg_itest(datatypes-roundtrip integration/datatypes/datatypes-roundtrip.cpp REQUIRES coroutine)
qpg_itest(wire-formats integration/protocol/wire-formats.cpp)
qpg_itest(listen-notify integration/notify/listen-notify.cpp REQUIRES coroutine)
qpg_itest(coro-api integration/api/coro-api.cpp REQUIRES coroutine)
qpg_itest(copy-owner integration/api/copy-owner.cpp REQUIRES coroutine)
qpg_itest(await-in-actors integration/api/await-in-actors.cpp REQUIRES coroutine)
qpg_itest(errors-sqlstate integration/errors/errors-sqlstate.cpp REQUIRES coroutine)
qpg_itest(database-api-extra integration/api/database-api-extra.cpp REQUIRES coroutine)
qpg_itest(param-roundtrip integration/serialization/param-roundtrip.cpp REQUIRES coroutine)
qpg_itest(resilience integration/resilience/coro-cancel-and-connection-loss.cpp REQUIRES coroutine)
# The reconnect contract (Huly QB-111): connect at ready, the handshake hook, refusals, runs, terminal disconnect.
qpg_itest(reconnect-contract integration/connection/reconnect-contract.cpp REQUIRES coroutine)
qpg_itest(lifecycle-in-query-callback integration/connection/lifecycle-in-query-callback.cpp REQUIRES coroutine)

if (QB_HAS_SSL)
    qpg_itest(connection-ssl integration/connection/connection-ssl.cpp REQUIRES ssl coroutine EXTRA_LABELS ssl)
endif ()

# -----------------------------------------------------------------------------
# BENCHMARK — wire benches daemon-free; prepared-throughput is live
# -----------------------------------------------------------------------------
qpg_bench(codec-decode benchmark/wire/codec-decode-bench.cpp EXTRA_LABELS wire)
qpg_bench(param-encode benchmark/wire/param-encode-bench.cpp EXTRA_LABELS wire)
qpg_bench(prepared-throughput benchmark/wire/prepared-throughput-bench.cpp REQUIRES live EXTRA_LABELS wire)
qpg_bench(prepared-storage-promotion benchmark/cache/prepared-storage-promotion-bench.cpp EXTRA_LABELS prepared)

# UNIT -- compile the public header as a consumer and every library source with DEBUG=1 (Huly QB-1284). The header probe
# refuses a compile without the macro; it is syntax-checked only, and adds no object to the module or the default build.
add_library(qbm-pgsql-debug-headers OBJECT EXCLUDE_FROM_ALL unit/build-contracts/debug-macro/public-headers.cpp)
target_link_libraries(qbm-pgsql-debug-headers PRIVATE qbm-pgsql)
qb_add_debug_macro_build_test(MODULE qbm-pgsql NAME debug-macro-sources
                              TARGETS qbm-pgsql-debug-headers qbm-pgsql)
