# Error handling

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

How `qbm-pgsql` reports failures: the `qb::pg::error::db_error` hierarchy, SQLSTATE codes, the coroutine error-result
model (`Reply<T>`) versus the C++ exceptions used at the field-decode and `with_transaction` seams, and the two
protocol-level containment mechanisms (the `noexcept` `onMessage` boundary and the malformed-frame drop via `not_ok()`)
that keep a hostile or misconfigured server from crashing your actor.

**Prerequisites:** [connection.md](./connection.md) (you need a connected `database`), [queries.md](./queries.md) (how
operations run) — **See also:** [transaction.md](./transaction.md), [results.md](./results.md), [types.md](./types.md)

**Include:** `#include <qbm/pgsql/pgsql.h>` — the error surface lives in namespace `qb::pg` and `qb::pg::error`.

`qbm-pgsql` is a compiled library (`qbm::pgsql`) — static by default, shared when `BUILD_SHARED_LIBS`/
`QB_BUILD_SHARED_LIBS` is on; link it with `target_link_libraries(app PRIVATE qbm::pgsql)`. It is not header-only.

---

## Summary

`qbm-pgsql` reports failures through three distinct channels, and choosing the right one for each call site is the whole
skill:

- **Error results (`Reply<T>`)** are the default for the coroutine API. `co_await db.execute(...)` yields a
  `qb::pg::Reply<T>`; you test `r.ok()` (or `if (r)`) and read `r.error()` on failure. No exception is thrown. This is
  the path for ordinary SQL and protocol errors.
- **Error callbacks (`on_error`)** are the default for the fluent (callback) API.
  `db.execute(sql, on_success, on_error)` invokes your `on_error` with a `qb::pg::error::db_error const&` when that
  command fails.
- **C++ exceptions** are used only at two seams: result extraction (`field.as<T>()` on a NULL or type-mismatched field
  throws `value_is_null` / `field_type_mismatch`), and the `with_transaction` scope, where you
  `throw qb::pg::transaction_abort{...}` to force a `ROLLBACK` and any other exception propagates after the rollback.

Underneath all three sits the protocol layer, which never lets a server-induced failure escape as an uncaught exception
or a synchronous transport teardown. A malformed frame or a throwing message handler is contained, the connection is
dropped cleanly, and every pending operation resumes with a failure instead of hanging or terminating the process.

A `qb::pg::error::db_error` carries the PostgreSQL severity, the raw `code` string, the `detail` text, and a decoded
`sqlstate::code` enumerator. You branch on the enumerator, not on five-character strings.

The three channels at a glance:

| Channel | Used by | Fires on | How you read it | Throws? |
|---|---|---|---|---|
| `Reply<T>` result | coroutine API (`co_await db.execute(...)`) | SQL + protocol errors | `r.ok()` / `if (r)`, then `r.error()` | no |
| `on_error` callback | fluent API (`db.execute(sql, on_ok, on_err)`) | SQL + protocol errors | `db_error const&` argument | no |
| C++ exception | `field.as<T>()` decode + `with_transaction` body | NULL / type-mismatch decode; `throw transaction_abort{...}` | `try`/`catch` (or `std::optional<T>` to avoid) | yes |

---

## Concepts

### The `db_error` hierarchy

<!-- src: qbm/pgsql/src/qbm/pgsql/error.h -->

All errors derive from `qb::pg::error::db_error`, which extends `std::runtime_error` with four PostgreSQL-specific
fields:

```cpp
namespace qb::pg::error {
class db_error : public std::runtime_error {
public:
    std::string    severity; // "ERROR", "FATAL", "PANIC", "WARNING", ...
    std::string    code;     // raw five-character PostgreSQL code string, e.g. "42P01"
    std::string    detail;   // additional server-supplied context
    sqlstate::code sqlstate; // decoded enumerator, e.g. sqlstate::undefined_table
};
}
```

The subclasses narrow the cause (base at the top; arrows point to derived types):

```mermaid
flowchart TD
    RE["std::runtime_error"] --> DE["db_error"]
    DE --> CE["connection_error"]
    DE --> QE["query_error"]
    QE --> TC["transaction_closed"]
    DE --> CL["client_error"]
    DE --> VN["value_is_null"]
    VN --> FN["field_is_null"]
    CL --> FT["field_type_mismatch"]
```

| Type                             | Role                                                                                                                                       |
|:---------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------|
| `db_error`                       | Base. Carries `what()`, `severity`, `code`, `detail`, `sqlstate`, and for a server error every other field (`server_fields()`).            |
| `connection_error`               | Connect, transport, handshake, or shutdown failure.                                                                                        |
| `query_error`                    | A server-reported SQL or protocol error during a command (the `ErrorResponse` path). Carries the full severity / code / detail / SQLSTATE. |
| `transaction_closed`             | A `query_error` subclass thrown when you operate on a finished transaction.                                                                |
| `client_error`                   | A user-supplied callback threw, or the connection dropped. Wraps the original message.                                                     |
| `value_is_null`, `field_is_null` | Result extraction hit a NULL field with a non-`std::optional` target. Not a server error.                                                  |
| `field_type_mismatch`            | Result extraction could not convert a field to the requested C++ type. A `client_error`; not a server error.                               |

`field_is_null` derives from `value_is_null`, which derives from `db_error`; both are field-decode failures, not wire
failures. See [results.md](./results.md) for how `as<T>()` raises them and how `std::optional<T>` avoids `value_is_null`
entirely.

### Every field the server sent

A server error carries more than its SQLSTATE: the constraint that a unique or foreign-key violation broke, the table,
column, schema and data type involved, the position of a syntax error in your query, a hint, the PL/pgSQL context. The
client keeps every field of the `ErrorResponse` in one shared `qb::pg::server_error_fields` (`db_error::server_fields()`,
null for an error the client raised) and reads them through `std::string_view` accessors, empty when the server did not
send the field (Huly QB-108):

| Accessor                                    | Protocol field | Typical content                                                 |
|:--------------------------------------------|:---------------|:----------------------------------------------------------------|
| `constraint_name()`                         | n              | `users_email_key` for a 23505, the FK name for a 23503          |
| `table_name()` / `schema_name()`            | t / s          | the relation the error is about                                 |
| `column_name()` / `data_type_name()`        | c / d          | the column of a 23502, the type of a domain error               |
| `hint()`                                    | H              | "Perhaps you meant to reference the column ..."                 |
| `position()`                                | P              | 1-based character index into your query, as decimal text        |
| `internal_query()` / `internal_position()`  | q / p          | a failing statement PL/pgSQL generated, and the index into it   |
| `where()`                                   | W              | the context: "PL/pgSQL function ... line 3 at RAISE"            |
| `severity_nonlocalized()`                   | V              | `ERROR` even when `severity` is localized (`ERREUR`)            |
| `file_name()` / `line()` / `routine()`      | F / L / R      | where in the server's source the error was raised               |

```cpp
auto r = co_await db.execute("insert_user", qb::pg::params{email});
if (!r.ok() && r.error().sqlstate == qb::pg::sqlstate::unique_violation) {
    if (r.error().constraint_name() == "users_email_key") { /* the email is taken */ }
}
```

The fields are shared by the error's copies and allocated only for a server error: `db_error`, and so every `Reply<T>`,
grows by one `std::shared_ptr` (16 bytes on a 64-bit target).
<!-- src: qbm/pgsql/src/qbm/pgsql/error.h:51,159,183,256 (in that order: server_error_fields; the db_error constructor from it; server_fields; the shared member); qbm/pgsql/src/qbm/pgsql/pgsql.h:4244-4245 (on_error_response keeps them) -->

### Notices

A statement can also emit notices — `RAISE NOTICE` / `RAISE WARNING`, an implicit index, a `DROP ... IF EXISTS` of
nothing. `db.on_notice([](qb::pg::notice const &n) { ... })` receives each one with the same fields (`qb::pg::notice` is
`server_error_fields`): `n.severity_nonlocalized`, `n.sqlstate`, `n.message`, `n.hint`, ... It runs on the connection's
thread as the message is read, must not drive the connection, and an exception escaping it is contained and logged.
Without a handler a notice is logged at INFO, as before.
<!-- src: qbm/pgsql/src/qbm/pgsql/error.h:75 (notice); qbm/pgsql/src/qbm/pgsql/pgsql.h:5675-5678,4457-4466 (in that order: on_notice; on_notice_response) -->

### What each path fills

When you receive a `db_error` (in a callback, on a `Reply`, or as a caught exception), the four fields are fully
populated for the `query_error` path. On the `connection_error` path only `what()` is meaningful and `sqlstate` stays
`sqlstate::unknown_code`. A `client_error` is different: it carries a fixed `severity` of `"ERROR"`, `code` `"00000"`,
`detail` `"client error"`, and a `sqlstate` of `sqlstate::successful_completion` (the decode of `"00000"`) — so do
**not** test `sqlstate == sqlstate::unknown_code` to detect a `client_error`.

### SQLSTATE codes

<!-- src: qbm/pgsql/src/qbm/pgsql/sqlstates.h -->

`qb::pg::sqlstate` is a namespace containing an unscoped `enum code` with one enumerator per PostgreSQL SQLSTATE in
the [errcodes appendix](https://www.postgresql.org/docs/current/errcodes-appendix.html), plus a leading `unknown_code`
sentinel for "no SQLSTATE decoded". The driver decodes the server's `C` field into this enumerator and stores it on
`db_error::sqlstate`, so you branch on a typed value:

```cpp
if (err.sqlstate == qb::pg::sqlstate::undefined_table) { /* missing relation */ }
if (err.sqlstate == qb::pg::sqlstate::unique_violation) { /* duplicate key */ }
if (err.sqlstate == qb::pg::sqlstate::serialization_failure) { /* retry the txn */ }
if (err.sqlstate == qb::pg::sqlstate::query_canceled) { /* statement timeout */ }
```

Enumerators you will reach for in practice include `undefined_table` (42P01), `unique_violation` (23505),
`foreign_key_violation` (23503), `serialization_failure` (40001), and `query_canceled` (57014). The full list is in
`src/qbm/pgsql/sqlstates.h`, grouped by SQL-state class.

The only conversion helper is `qb::pg::sqlstate::code_to_state(std::string const&)`, which maps a raw five-character
code to the enumerator (the driver calls it internally). There is **no** `sqlstate::to_string` — an older error.h
docstring mentions one, but it does not exist; compare against the enumerator, and use `db_error::code` if you need the
raw string for logging.

### Where exceptions are used, and where they are not

Server SQL and protocol errors **do not throw** in the coroutine API. `co_await db.execute(...)` always returns a
`Reply<T>`; a failed query is a `Reply` with `ok() == false`, never a thrown `query_error`. Likewise the fluent API
routes the failure to your `on_error` callback. The `query_error` exception type exists because `db_error` is an
exception hierarchy and because the field-decode and `with_transaction` seams do throw — but you will rarely catch a
`query_error` directly.

Exceptions are the contract only at two places:

1. **Field extraction.** `field.as<T>()` throws `value_is_null` / `field_is_null` / `field_type_mismatch`. Guard with
   `std::optional<T>` or check `field.is_null()` first (see [results.md](./results.md)).
2. **`with_transaction` control flow.** `throw qb::pg::transaction_abort{err}` tells the scope to roll back and surface
   `err` as a `Reply::failure`. Any other exception thrown inside the body also triggers a `ROLLBACK`, then propagates
   out.

If a user callback throws on the fluent path, the driver wraps it in `client_error` rather than letting it escape into
the I/O loop. What an `.error()` callback throws is contained and logged: its chain has failed already.

---

## Steps and examples

### Handle a failed coroutine operation

<!-- src: qbm/pgsql/tests/integration/errors/errors-sqlstate.cpp:155-171 -->

```cpp
#include <qbm/pgsql/pgsql.h>
#include <qb/io/async/coroutine.h>

using namespace qb::pg;

qb::io::async::task<void> run(tcp::database &db) {
    auto r = co_await db.execute("SELECT * FROM non_existent_table");
    if (!r.ok()) {
        error::db_error const &e = r.error();
        // e.what()      -> server message
        // e.code        -> "42P01"
        // e.sqlstate    -> sqlstate::undefined_table
        // e.severity    -> "ERROR"
        if (e.sqlstate == sqlstate::undefined_table) {
            // create the table, fall back, etc.
        }
        co_return;
    }
    results rows = std::move(r).result();
    // ... use rows
}
```

`ok()` and the explicit `operator bool` are equivalent. Do **not** call `result()` on a failed `Reply` — the value is
default-constructed and meaningless. Read `error()` instead.

### Handle a failure on the fluent (callback) API

<!-- src: qbm/pgsql/tests/integration/errors/errors-sqlstate.cpp:136-153 -->

```cpp
#include <qbm/pgsql/pgsql.h>

using namespace qb::pg;

db.execute(
    "SELECT * FROM missing_table",
    [](transaction &, results) { /* success: never reached here */ },
    [](error::db_error err) {
        if (err.sqlstate == sqlstate::undefined_table) {
            // handle the missing relation
        }
    });
```

For a chain of statements that should share one failure handler, enqueue them on the same `transaction&` and append a
single `.error([](error::db_error const& e){ ... })` node. The driver runs it when the chain reaches a failed state (the
`End` / `Error` command; see [transaction.md](./transaction.md)).

### Abort a `with_transaction` scope

<!-- src: qbm/pgsql/src/qbm/pgsql/with_transaction.h -->

Inside a `with_transaction` body, a failed step is still a `Reply`, not an exception. To stop the block and force a
`ROLLBACK`, convert that `Reply` failure into a `transaction_abort`:

```cpp
#include <qbm/pgsql/pgsql.h>

using namespace qb::pg;

qb::io::async::task<Reply<void>> transfer(tcp::database &db, int from, int to, int amount) {
    co_return co_await with_transaction(db, [&](transaction &tr) -> qb::io::async::task<void> {
        // Bind $1 and $2 by name as here, or inline with tr.query(sql, arg1, arg2).
        // execute() has no overload that binds inline SQL.
        auto prep = co_await tr.prepare("move_funds",
            "UPDATE accounts SET balance = balance + $1 WHERE id = $2",
            type_oid_sequence{oid::int4, oid::int4});
        if (!prep.ok())
            throw transaction_abort{prep.error()};

        auto debit = co_await tr.execute("move_funds", params{-amount, from});
        if (!debit.ok())
            throw transaction_abort{debit.error()};

        auto credit = co_await tr.execute("move_funds", params{amount, to});
        if (!credit.ok())
            throw transaction_abort{credit.error()};

        co_return;
    });
}
```

`with_transaction` catches `transaction_abort`, issues `ROLLBACK`, and returns `Reply<void>::failure(err)` carrying the
error you threw. It does **not** rethrow. Any **other** exception thrown after `begin` also triggers a best-effort
`ROLLBACK`, then is rethrown out of the task — your outer coroutine (or `run_sync`) must handle it. A failed `begin`
short-circuits to `Reply::failure` without running the body; a failed `commit` rolls back and returns the commit error.

### Drain a fluent batch and inspect the final status

<!-- src: qbm/pgsql/src/qbm/pgsql/transaction.h -->

If you drive the fluent API and want one aggregate verdict at the end, call `Transaction::await()`, which drains the
queued work and returns a `status`:

```cpp
auto st = db.execute("...", on_ok, on_err).await();
if (!static_cast<bool>(st)) {           // explicit operator bool
    error::db_error &e = st.error();
    (void) e;
}
```

`status::operator bool` is `true` only when the drained batch is clean: the command queue ran without a failed
sub-result **and** the recorded `sqlstate` is still `sqlstate::unknown_code`. If the transaction already recorded a
failure before `await()`, that failure is surfaced — `await()` never reports a false success. The `operator bool` is
`explicit`, so cast when assigning to a `bool`.

### Statement-timeout errors

A statement timeout (configured via the connection / transaction timeout, which is a `qb::duration`) surfaces as an
ordinary `db_error`, usually with `sqlstate::query_canceled` (57014). There is no dedicated exception or `Reply`
variant — handle it on the normal `!r.ok()` path and branch on the SQLSTATE if you want to distinguish a cancel from
other failures. See [connection.md](./connection.md) and [transaction.md](./transaction.md) for setting timeouts.

---

## Protocol-level containment

Two mechanisms in the wire-protocol layer (`pgsql.h`, the `qb::protocol::pgsql<IO_>` framer and the `Database` message
router) ensure a malicious or broken server cannot crash your actor. You do not call these directly, but understanding
them tells you what to expect when a connection misbehaves.

### The `noexcept` `onMessage` boundary (pre-auth DoS containment)

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:360-389 (onMessage) -->

`qb::protocol::pgsql<IO_>::onMessage` is declared `noexcept final` — it is the qb-io seam that hands each decoded frame
to the message handler. Because it is `noexcept`, any exception thrown by a handler would call `std::terminate` and kill
the process. A hostile or misconfigured server can provoke a throw **before the connection is even established**: a
malformed SCRAM-SHA-256 server message makes the attribute parser, the iteration-count parse, or the PBKDF2 step throw.
Left unguarded, that is a pre-auth denial-of-service: a single crafted startup reply terminates the actor.

The framer contains it by wrapping the dispatch in `try`/`catch` and converting any escape into a clean drop:

```cpp
void onMessage(std::size_t) noexcept final {
    if (!message_) [[unlikely]]
        this->not_ok();
    if (!this->ok()) {
        reset();
        return;
    }
    message_->reset_read();
    try {
        this->_io.on(std::move(message_));        // handler may throw
    } catch (std::exception const &e) {
        QB_LOG_CRIT("[pgsql] exception in message handler, dropping connection: " << e.what());
        this->not_ok();
    } catch (...) {
        QB_LOG_CRIT("[pgsql] unknown exception in message handler, dropping connection");
        this->not_ok();
    }
    reset();
}
```

`not_ok()` marks the protocol invalid; the I/O layer then disposes the transport and fires
`qb::io::async::event::disconnected`. The disconnect handler fails every pending query and **resumes a
pending `connect()` awaiter with `false`**. Check `error()` and `down_reason()`. The supported auth methods are `Ok` (0), Cleartext
(3), MD5 (5), and SCRAM-SHA-256 (10/11/12). The client refuses any other without throwing: `error()` names it,
`down_reason()` is `handshake_refused`, and a retry policy makes no other attempt (see
[connection.md](./connection.md)). A request that comes out of the exchange's order, whatever its method, is a protocol
violation first: that attempt fails, and a policy makes the next one.

### Malformed-frame drop via `not_ok()`

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:280-344 (getMessageSize) -->

The input pipe keeps the prefix until the entire message is consumed. After all five header bytes arrive,
`getMessageSize()` decodes the big-endian length once. The length includes its own four bytes and excludes the
one-byte tag. A wire length must be between 4 bytes and 256 MiB inclusive. The client also checks the entire
frame, including the tag, against `max_message_size()` as soon as the header arrives. The default limit is
100 MiB. For larger rows, call `db.set_max_message_size(bytes)` before reading them. Above 200 MiB, also call
`db.set_max_read_buffer_size(bytes)` because the TCP input buffer has its own 200 MiB default limit. Size both
limits for the complete frame, including the tag. Lowering the message limit also affects a frame still arriving.
A shorter header waits for the next read. A frame over the message limit disconnects with `message_too_large` as soon as
the header is complete. The wire's own bounds and those of a start-up (see [connection.md](./connection.md)) are asked
first: a length outside them ends the link as a protocol error (`protocol`), whatever the limit is.

The pipe collects the frame. Once its last byte is there, the framer copies it into an owned message, once. The next
frame stays in the pipe. A declared length alone never allocates space for a missing body. Resetting the protocol
forgets the frame under way.

An invalid length marks the protocol for disposal before any part of the message is copied. So does a message there is no
memory for: the link ends, and each statement waiting is told `database disconnected`.

```cpp
const auto wire_len = qb::endian::from_big_endian(network_len);
if (wire_len < sizeof(network_len) || wire_len > qb::pg::PG_PROTOCOL_MAX_MESSAGE_BYTES) {
    QB_LOG_CRIT("[pgsql] Invalid wire message length " << wire_len << " (must be 4.." << qb::pg::PG_PROTOCOL_MAX_MESSAGE_BYTES
                                                       << "); dropping connection");
    // The I/O layer disposes the connection and notifies pending queries and connect awaiters.
    reset();
    this->not_ok();
    return 0;
}
```

The critical detail is that `not_ok()` is the **only** correct teardown from inside the read handler. It defers disposal
to the I/O layer so that `event::disconnected` fires, which fails every queued query and resumes any pending `connect()`
awaiter. An earlier implementation tore the transport down synchronously from inside the read handler **without** firing
`disconnected`; queued query awaiters and a pending `co_await connect()` then hung forever, and a read watcher was left
on a closed fd. Never tear the transport down synchronously from a read handler — mark `not_ok()` and let the loop
unwind it.

The same `RowDescription` and other handlers also defend against server-controlled lengths: a missing or negative column
count, for example, is rejected (`result(false)` plus an empty row description) instead of widening a negative
`smallint` into a huge `size_t`.

---

## Pitfalls

- **Do not read `result()` on a failed `Reply`.** It is default-constructed. Always gate on `r.ok()` / `if (r)` first.
- **`sqlstate::to_string` does not exist.** Compare against the `sqlstate::code` enumerator (
  `err.sqlstate == sqlstate::unique_violation`), and use `err.code` for the raw string in logs. Do not transcribe the
  non-existent helper from the error.h docstring.
- **Server errors are results, not exceptions, on the coroutine path.** Wrapping `co_await db.execute(...)` in `try`/
  `catch (query_error&)` catches nothing for an ordinary SQL failure — check the `Reply`.
- **`transaction_abort` is `qb::pg::transaction_abort`, not in the `error::` namespace**, and it is the deliberate
  signal for `with_transaction` to roll back. Throwing any other exception type still rolls back but then propagates out
  of the task.
- **`status::operator bool` is explicit.** Cast it (`static_cast<bool>(st)` or `if (st)`); do not assign it to a `bool`
  implicitly.
- **A throwing message handler is a process killer if you bypass the framer.** Custom protocol extensions invoked from
  `onMessage` must not rely on exceptions propagating out — that seam is `noexcept` and only catches at the framer's
  `try`/`catch`. Mark failure with `not_ok()`-style logic instead.
- **Never tear down the transport synchronously from a read handler.** Use `not_ok()` so `event::disconnected` fires and
  pending awaiters resume; a synchronous teardown leaves queries hung and the connect awaiter unresumed.
- **Retired time-type tokens never appear in error handling.** SQLSTATE decoding and timeouts use `sqlstate::code` and
  `qb::duration` respectively; the `timestamptz` mapping (`qb::wall_time`) is a [types.md](./types.md) concern, and
  tokens such as `qb::Timestamp` or `to_timestamp(` are gone — do not reintroduce them.

---

## See also

- [actors.md](./actors.md) — what a dropped link and a `kill()` each do to a parked `co_await`
- [connection.md](./connection.md) — connect failures, `connection_error`, timeouts, the disconnect path
- [transaction.md](./transaction.md) — `await()`, `status`, `with_transaction`, the fluent `.error(...)` node
- [queries.md](./queries.md) — how each operation surfaces `Reply<T>` and `on_error`
- [results.md](./results.md) — `as<T>()` and the `value_is_null` / `field_type_mismatch` exceptions
- [types.md](./types.md) — type mapping, including `timestamptz` → `qb::wall_time`
