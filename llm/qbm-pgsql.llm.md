<!-- Verified-against: qbm-pgsql @ qb 3.3.0. Source of truth: the headers under qbm/pgsql/src/qbm/pgsql/. -->
# qbm-pgsql — LLM concepts (write correct code)

Asynchronous PostgreSQL client for the qb C++ actor framework. Speaks the
PostgreSQL v3 wire protocol directly over qb-io (no libpq). Compiled library
(**STATIC** by default, **SHARED** when `QB_BUILD_SHARED_LIBS`/`BUILD_SHARED_LIBS`
is set), alias `qbm::pgsql`. Public namespace `qb::pg`; implementation in
`qb::pg::detail`. Umbrella header `<qbm/pgsql/pgsql.h>`. C++20 by default (C++23 with
`QB_CXX_STANDARD=23`).

> **Source of truth.** Verify every signature against the headers under
> `qbm/pgsql/` (esp. `pgsql.h`, `src/qbm/pgsql/transaction.h`, `src/qbm/pgsql/resultset.h`,
> `src/qbm/pgsql/type_mapping.h`, `src/qbm/pgsql/common.h`, `src/qbm/pgsql/pg_reply.h`). The human docs are
> `qbm/pgsql/README.md` and `qbm/pgsql/readme/`. Never invent an API.

---

<!-- llms-txt:lead -->
> qbm-pgsql is the PostgreSQL client of the qb Actor Framework (QBAF), C++20-first: a
> non-blocking client that speaks the PostgreSQL v3 frontend/backend wire protocol directly
> over qb-io, with **no libpq** — connection handshake, SCRAM-SHA-256 / MD5 / cleartext
> authentication, the simple and extended query protocols, prepared statements, transactions
> and savepoints, COPY, and LISTEN/NOTIFY. The same method names serve `co_await` and callback
> styles. A **compiled**
> library — link `qbm::pgsql` — behind one umbrella header, `<qbm/pgsql/pgsql.h>`.

Six rules decide whether generated qbm-pgsql code is correct; everything else is detail.

1. **`connect()` is an awaiter, not a call.** `co_await` it, or drive it with `run_sync`; a
   discarded `db.connect(...)` does nothing at all. There is no blocking `connect()` and no
   `connect` callback overload. Callbacks only *enqueue* — nothing reaches the wire until
   `run_once()` / `run()` / `await()` runs on the connection's thread (an actor's tick does it).
2. **One `database` is one I/O thread and one serial wire stream.** Never block the loop in a
   callback or coroutine except through `co_await`. `Transaction` and `database` are
   non-copyable and non-movable — hold them by pointer or reference.
3. **There are no nested transactions.** `with_transaction` inside an open block fails fast
   with a `client_error`; PostgreSQL has one transaction per session and would silently
   flatten the nesting. Use savepoints to nest units of work.
4. **`bool(results)` is row-presence, not DML success.** An `INSERT`/`UPDATE`/`DELETE` that
   returns no rows is falsy — use `rows_affected()`. `row` and `field` are non-owning views
   into a `results`; using one after a callback returns is undefined behaviour unless you took
   `deep_snapshot()`. A coroutine `Reply<resultset>` is already a snapshot.
5. **A NULL read throws.** `field.as<T>()` on a NULL, non-optional `T` throws
   `error::value_is_null`; read as `std::optional<T>` or check `is_null()` first.
6. **The DSN puts the database name in brackets**, `...:5432[mydb]`, not `.../mydb`. The
   scheme does **not** select TLS: the transport is the alias (`tcp::database` vs
   `tcp::ssl::database`), a compile-time choice, and `tcp::ssl::database` exists only under
   `QB_HAS_SSL`. TLS certificate verification is off by default — set
   `connection_options::ssl_verify = ssl_verify_mode::full` and pass the options to
   `connect(connection_options)`. There is no libpq `sslmode` string parsing.
<!-- /llms-txt:lead -->

## 1. Purpose

Connect to PostgreSQL, run simple and prepared SQL, drive transactions /
savepoints, decode typed result sets, and consume LISTEN/NOTIFY — all
non-blocking on the qb-io event loop, with the **same method names** exposed in
two completion styles (coroutine `co_await` and callback). It is a client, not
an actor: you can hold a `database` inside an actor, but the API dependency is
qb-io, not qb-core.

---

## 2. Mental model

- **One async client = one serial wire stream.** `qb::pg::tcp::database` is a
  single object that owns one non-blocking TCP (or TLS) socket. Queries queue
  behind one another and complete in order. It runs on **one** qb-io thread /
  `VirtualCore`; never share a `database` or a `results` across threads.
- **The client _is_ the root `Transaction`.** `database` inherits
  `detail::Transaction`. Once connected you call `execute` / `query` / `prepare`
  / `begin` directly on it; a `begin(...)` hands you a child `transaction&` for
  the in-transaction work.
- **Two interchangeable completion models, same names:**
  - **Coroutine** — single-op overloads **without** callbacks return a
    `[[nodiscard]] pg_reply_awaiter<T>` (`execute`, `query(sql)`, `prepare`,
    `begin`/`commit`/`rollback`, savepoints, `notify`/`listen`). The inline
    `query(sql, args...)` returns `qb::io::async::task<Reply<T>>` while admitting
    Parse/Describe and Bind/Execute as one logical queued command. `copy_out`,
    `copy_in`, and `query_stream` also return `qb::io::async::task<Reply<T>>`.
    Either way `co_await` yields `Reply<T>` (`T` = `resultset`, `PreparedQuery`,
    or `void`), and nothing happens until you `co_await` it (or `run_sync` it).
    A coroutine parked on one shows as `"pgsql"` in qb's
    `CoroutineScheduler::dump()` (on `connect()`, `"pgsql connect"`) when its
    thread tracks suspensions (3.3).
  - **Callback** — overloads **with** success/error lambdas return
    `transaction&` for fluent chaining and only **enqueue** work. The queue
    drains when a thread runs `qb::io::async::run_once()` / `run()` on that
    connection's thread (an actor's `VirtualCore` tick does this for you), or
    when you call `await()` for a synchronous drain + `status` snapshot.
  - Pick one style per call stack. Do **not** drop an undriven coroutine awaiter
    inside a callback body.
  - Callback `savepoint` contains a failed child after `ROLLBACK TO` and `RELEASE`
    both succeed. Its error callback runs once after cleanup; the outer callback transaction
    continues and may commit. Failed savepoint creation or cleanup aborts the
    outer block. An exception in `then` becomes a client error visible to a
    following `error` and to `await()`; it does not undo SQL already committed.
- **Wire protocol.** Simple-query protocol (`execute`/`query`) sends raw SQL;
  extended-query protocol (`prepare` then parameterized `execute`) does
  Parse/Bind/Execute with **binary** parameters and a bounded prepared-statement
  LRU (default capacity 100, `db.prepared_cache_capacity(n)`); a statement it evicts
  is closed on the server too (a protocol `Close` message for it rides in the evicting
  Parse's own message, so the backend holds no more statements than the cache). A statement
  whose cached plan a DDL made stale (0A000 from `RevalidateCachedQuery` refusing its Bind)
  is re-prepared before it is bound again, the refused execution retried once outside a
  transaction block; a 0A000 after BindComplete is the execution's, the caller's error
  (Huly QB-114). Framing, auth (SCRAM-SHA-256 / MD5 / cleartext), and type
  codecs are all in-module. SCRAM-SHA-256 is **mutual**: the client verifies the
  server's SASLFinal `ServerSignature` and refuses `AuthenticationOk` if a SCRAM
  exchange started but that signature never verified — so a server that cannot
  prove it knows the credential (impersonator / active MITM) is rejected.
- **`run_sync` bridge.** `qb::io::async::run_sync(awaiter)` blocks the current
  thread until one awaiter resolves — the idiom for setup / tests / one-shot
  code outside a coroutine.

---

## 3. Core concepts (minimal compilable snippets)

All snippets assume:

```cpp
#include <qbm/pgsql/pgsql.h>
#include <qb/io/async.h>
using namespace qb::pg;             // database, results, params, oid, Reply, ...
```

### 3.1 Connect

`connect()` returns an awaiter — there is **no** blocking `bool connect()` and
**no** `connect(on_ok, on_err)` callback overload. Drive it with `co_await` or
`run_sync`. Result is `bool`: `true` once the connection is **ready** —
authentication, the first `ReadyForQuery`, the `set_handshake()` hook and the
replay of the listened channels all ran (§3.12); `false` when the attempt failed
or was refused (`db.down_reason()`, `db.error()`). One attempt;
`connect_with_retry(policy)` makes several.

```cpp
qb::io::async::init();
qb::pg::tcp::database db;

// DSN form: scheme://[user[:password]@]host[:port][database]
// NOTE: the database name is in SQUARE BRACKETS, not "/db".
if (!qb::io::async::run_sync(db.connect("tcp://user:secret@localhost:5432[mydb]"))) {
    // handshake failed — read state via db.error() / db.has_error()
}
```

Overloads (all return `connect_awaiter`): `connect()` (stored options),
`connect(qb::duration timeout)` (override the deadline of the whole attempt),
`connect(std::string const& dsn)` (the string defines this connection's options, its
`?channel_binding=...&require_auth=...&ssl_verify=...` parameters included, then connect),
`connect(connection_options opts)` (fully-specified options — the only way to set
the fields the DSN string cannot carry: `connect_timeout`, the TLS material, keepalive),
`connect(connection_options opts, transport_io_type&& raw_io)` and
`connect_with_retry(connection_options opts, RetryPolicy)` (an adoption and a run under
`opts`); each form's argument defines that connection's options, and on a ready
connection a form with options answers `true` only under equal options -- those its
connect was given, whatever `enable_keepalive()` set since -- (else `false`),
`connect(dsn, transport_io_type&& raw_io)` (adopt an already-connected transport for the
first connection: the handshake runs on it, a reconnection dials the DSN; on
`tcp::ssl::database` the caller must have run the SSLRequest and the TLS handshake on it;
made on a busy or ready connection it is refused at the call -- the transport closed
there, `false` whenever it is awaited — Huly QB-1096, QB-1284).

A `connect()` kept in a variable may be awaited more than once: each `co_await` answers of
the connection as it is then (Huly QB-1342). A form given options (a DSN or a struct)
keeps them for all its awaits: ready, it answers `true` only under equal options; idle or
down, it connects under them, and they are installed when that attempt begins, so two
calls made first and awaited later each ask for their own, and a call that is never
awaited leaves the connection's options as they were (through 3.3.0 they were written at
the call, Huly QB-1284). Made while a connection, a handshake or a run is in progress, it
answers `false` until a `co_await` finds the connection ready. An adoption's transport
serves one `co_await`. Do not make a `connect(dsn)` only to store options: give them to
the constructor, or to the call you await.

`connection_options` fields (parsed from the DSN or set by hand):
`alias`, `schema`, `uri` (`host:port` or `/path` for a Unix socket), `database`,
`user`, `password`, `connect_timeout` (`qb::duration`, **default 10 s**),
`ssl_verify` (`ssl_verify_mode`, **default `ssl_verify_mode::none`**),
`ssl_root_cert`/`ssl_cert`/`ssl_key` (optional PEM paths: private CA + client-cert mTLS),
`channel_binding` (`channel_binding_mode`, libpq's values: `disable` never binds --
reaches a server whose certificate gives no end-point hash, Ed25519 --, `prefer` **default**
in every build, `require` refuses anything
but a completed SCRAM-SHA-256-PLUS binding, and refuses a non-TLS link before sending),
`require_auth` (libpq's list: `password`, `md5`, `scram-sha-256`, `gss`, `sspi`, `oauth`, `none`, or
their `!` negations; **empty = all**; a request outside it is refused before it is
answered), `keepalive_interval/idle/probes`. The DSN only carries
user/password/database/host:port and, after the database, `?channel_binding=...`,
`&require_auth=...`, `&ssl_verify=...` (libpq's URI parameters; any other text there is refused, naming it); set the
rest on the struct (the DSN **cannot** carry the TLS material). A `=` in the user and the password is sent as written;
elsewhere before the `]` it ends the alias or is refused; white space before the `]` is stripped; a string has no
escaping (the user cannot carry `:`, `@`, `[`; the password `@`, `[`; the database `]`, `=`, `?`), the struct carries
any byte. A connect form given a string it refuses answers `false`, never throws (on a ready connection the session and
`error()` stay as they are; `parse()` says why); `connect()` with options decides at its call (made while a connection
is in progress: `false`). User-defined literals: `"...dsn..."_pg → connection_options`,
`"label"_db → dbalias`.

**TLS verification — `ssl_verify_mode { none, full }`.** `none` (default) is
encrypt-only with no certificate check (≈ libpq `sslmode=require`), and logs a
one-time warning per TLS client specialization across actor cores; `full` verifies the chain **and** hostname (≈ libpq
`verify-full`), and on a type that makes no TLS (`tcp::database`, a socket) is refused before any link, naming the TLS
type -- never ignored. Note that even under `none`, SCRAM-SHA-256 still mutually
authenticates the *server* (see §2) — it is the TLS channel and any non-SCRAM
auth that stay unauthenticated. libpq's intermediate
`verify-ca` is intentionally not offered. A **private CA** (`ssl_root_cert`) and a
**client certificate** for mutual TLS (`ssl_cert` + `ssl_key`, both required) are
optional PEM paths on the struct; a bad path fails the connect **closed**. Because
the DSN string cannot carry these, set them on a `connection_options` and use the
`connect(connection_options)` overload:

```cpp
auto o = qb::pg::connection_options::parse(dsn);   // also: "...dsn..."_pg
o.ssl_verify    = qb::pg::ssl_verify_mode::full;    // verify chain + hostname
o.ssl_root_cert = "internal-ca.pem";                // optional: validate against a private CA
o.ssl_cert = "client.pem"; o.ssl_key = "client.key"; // optional: client certificate (mTLS)
if (!co_await db.connect(o)) co_return;                              // tcp::ssl::database
```

#### Connection and result helpers

- `qb::pg::database<IO>` selects the transport. Both `socket://` and `unix://` name a Unix socket.
- Before connecting, call `set_startup_option(key, value)` or `application_name(name)`. A name that
  begins with `_pq_.` is a protocol option: a server that does not know it says so, and the session goes on without it. Read the stored values with `startup_options()`.
- `enable_keepalive(interval, idle, probes)` sets TCP keepalive in seconds with a probe count. The defaults for `idle` and `probes` are 60 and 3.
- `is_connection_usable()` checks whether the connection admits work. `is_connection_alive()` checks the session and socket for local signs of failure.
- `max_message_size()` defaults to 100 MiB per frame, including the tag. To fetch larger rows, pass the byte limit to `set_max_message_size`, inherited from qb-io.
- `scram_authenticated()` reports a completed SCRAM exchange on the current link. `get_timeout()` returns the stored statement timeout.
- `qb::pg::await(tr)` calls the blocking `tr.await()`. On a `Reply<T>`, `value_or(fallback)` supplies a value on failure.
  `and_then(fn)` calls `fn` on success and otherwise forwards the error to the returned reply type.
- On `results`, `one<Ts...>()` returns the first tuple or `std::nullopt`. `all<Ts...>()` builds a vector of tuples.
  `rows<Ts...>()` decodes lazily. Keep the result set alive while using the view.

### 3.2 Simple query (coroutine + callback)

```cpp
// Coroutine: co_await yields Reply<resultset>.
qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
    auto r = co_await db.query("SELECT 42 AS answer");   // query == execute(sql)
    if (r) {                                             // if (r) / r.ok()
        int answer = r.result()[0]["answer"].as<int>();  // r.result() is the resultset
        std::cout << answer << '\n';
    } else {
        std::cerr << r.error().what() << '\n';           // r.error() is error::db_error
    }
    co_return;
}());

// Callback: success lambda is (transaction& tr, results result).
db.execute("SELECT 1",
    [](transaction& tr, results result) { /* use result here (borrowing!) */ },
    [](error::db_error const& e)        { /* failure */ })
  .await();                                              // synchronous drain
```

`await()` returns its `status` by value, and the failure is read on it:
`auto st = db.await(); if (!st) { auto const &why = st.error(); }`. Do not read `db.error()` after
it instead -- outside the connection's callbacks, on a ready connection, `await()`
resets it as it returns, so a failed statement is missed -- and do not bind `db.await().error()`: `status::error()` is a
reference into a temporary that ends with the statement (Huly QB-1284).

`query(sql)` is just `execute(sql)` exposed for `co_await` ergonomics inside
`with_transaction` bodies. `discard_query` / `discard_error` are the no-op
success/error sinks for fire-and-forget callback steps.

Every callback overload (`begin`, `savepoint`, `execute`, `prepare`, `then`, `success`,
`error`, `execute_file`, `prepare_file`, `notify`, `listen`, `unlisten`, `unlisten_all`)
follows the same ownership rule.

The statement owns its callback until it has been called: a temporary is moved in, one
given by name is copied, and `std::ref(callback)` shares yours, to be kept alive until
it has been called. A name whose copy may not be the same callable does not compile,
and the message says what to write. `std::move(callback)` or `std::ref(callback)` for
a type that does not copy, a `std::function`, a `mutable` lambda with a capture or an
object whose call operator is not const; `std::ref(callback)` for a polymorphic class
that is not `final`, a CRTP base or a class that shares itself.

A const name is called as const. A function given by name stays a function reference.
If the copy throws, the call propagates the exception and queues nothing. As in 3.3.0,
moving a base reference into a statement takes only the base.

As in 3.3.0, `listen`, `unlisten` and `unlisten_all` always copy a named success
callback as `std::decay_t`, without its const qualification. Move a success callback
that cannot be copied or share it with `std::ref(callback)`. Their error callbacks
follow the rule for `execute`.

### 3.3 Prepared statements

`prepare(name, sql, type_oid_sequence types = {})` then parameterized
`execute(name, params)`. Parameters are sent in **binary**. `params` is
`detail::QueryParams`; build it from values with brace-init.
`type_oid_sequence = std::vector<oid>`.

```cpp
// Coroutine prepare + execute:
qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
    auto p = co_await db.prepare("ins_user",
                 "INSERT INTO users(name, age) VALUES ($1, $2)",
                 {oid::text, oid::int4});                 // optional OID hints
    if (!p) co_return;                                    // Reply<PreparedQuery>

    auto e = co_await db.execute("ins_user", params{std::string("ada"), 36});
    if (!e) std::cerr << e.error().what() << '\n';
    co_return;
}());

// Callback prepare + execute:
db.prepare("sel_user", "SELECT name FROM users WHERE id = $1", {oid::int4},
           discard_prepare, discard_error)
  .execute("sel_user", params{42},
           [](transaction&, results r) { /* ... */ }, discard_error)
  .await();
```

- **NULL parameter** → bind `std::optional<T>{}` (empty) → SQL NULL.
- `prepare_file(name, path, types)` / `execute_file(path)` load SQL from a file
  (file read is **blocking** on the I/O thread); a file that cannot be read whole is an error, and nothing is sent. On a file error, the callback forms call `on_error` during the call, then
  throw the same `error::query_error`. Awaited statements give a failed `Reply`. A refused allocation throws
  `std::bad_alloc` in either form and calls no error callback.
- The prepared-statement cache is a **bounded LRU** (default 100,
  `db.prepared_cache_capacity(n)`; `0` restores the default). Heavy churn evicts the
  least recently used statement, on the server as well: its protocol `Close` message travels
  in the evicting Parse's message (after a shrink, in the next Parse or Bind). Executing
  an evicted name fails client-side with a `client_error` (the log names the statement) — prepare it again; the name is
  free on the server. A statement must be prepared before it is executed (Huly QB-207).
- A DDL that changes a prepared statement's result columns (`ALTER TABLE ... ADD COLUMN`
  under a `SELECT *`, a column type change) makes the server refuse its Bind with 0A000,
  routine `RevalidateCachedQuery`. The client marks the statement and re-prepares it
  (`Close` + `Parse` + `Describe`, one round trip) before binding it again, with the result
  formats of the NEW columns. Only the execution whose Bind was refused, and only outside a
  transaction block, is retried -- once, the caller seeing its result and not the 0A000.
  Inside a block the 0A000 reaches the caller (the block is aborted); an execution sent while
  the block is failed is bound as it is and gets the server's 25P02; the first one once the
  block is live again (`ROLLBACK`, `ROLLBACK TO SAVEPOINT`) re-prepares first. A 0A000 that
  arrives AFTER BindComplete is not the statement's -- the execution raised it, e.g. a
  function that `EXECUTE`s a SQL-level prepared statement -- and is the caller's error:
  nothing is replayed (a sequence's `nextval` would run twice), re-prepared or marked.
  `stats().prepared_replans` counts the re-preparations (Huly QB-114).

### 3.4 Transactions + savepoints

**Coroutine — prefer `with_transaction`** (auto BEGIN / COMMIT / ROLLBACK):

```cpp
qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
    auto tx = co_await with_transaction(db, [](transaction& tr)
                                            -> qb::io::async::task<void> {
        auto a = co_await tr.execute("INSERT INTO t(v) VALUES (1)");
        if (!a) throw transaction_abort{a.error()};      // → ROLLBACK, Reply::failure
        auto saved = co_await tr.savepoint("sp1");
        if (!saved) throw transaction_abort{saved.error()};
        auto b = co_await tr.execute("INSERT INTO t(v) VALUES (2)");
        if (!b) {
            auto restored = co_await tr.rollback_savepoint("sp1");
            if (!restored) throw transaction_abort{restored.error()};
        }
        co_return;
    });
    // tx is Reply<void> (or Reply<T> if the body returns T). Normal return → COMMIT.
    if (!tx) std::cerr << "tx failed: " << tx.error().what() << '\n';
    co_return;
}());
```

- Body returns normally → `COMMIT`. Throw `transaction_abort{err}` → `ROLLBACK`,
  mapped to `Reply::failure(err)` (no rethrow). Any other exception after BEGIN
  → `ROLLBACK` and rethrow. A body that ends its own block and leaves one open by
  plain SQL (`COMMIT; BEGIN; ...`): the unit ends that one by what it answers; lost
  with the unit's session, it was never committed: `connection is not established`
  (its COMMIT in flight then: the outcome unknown, SQLSTATE 08007). The unit reads
  what its own session left, whatever follows, after the connection's destruction too.
- The unit owns its body until the unit has ended: a temporary is moved in, one given
  by name is copied, and `std::ref(callback)` shares yours, to be kept alive until the
  unit has ended. A name whose copy may not be the same callable does not compile, and
  the message says what to write. `std::move(callback)` or `std::ref(callback)` for a
  type that does not copy, a `std::function`, a `mutable` lambda with a capture or an
  object whose call operator is not const; `std::ref(callback)` for a polymorphic
  class that is not `final`, a CRTP base or a class that shares itself.
- `with_transaction` also refuses a body its coroutine frame cannot align, copy or
  move. Name it and give `std::ref(name)`. Even a moved polymorphic class that is not
  `final` or a moved CRTP base is refused because moving through a base reference
  would take only the base. Share the object or pass the complete final class. A
  function given by name stays a function reference. The call that makes the unit
  propagates exceptions from the copy or move. Keep a shared body and what it reads
  alive until the unit completes or is destroyed. A view into an owned body expires
  with the unit. The unit is lazy: first awaited once its connection is destroyed, it
  answers the refusal every statement gets then, and the body never runs.
- Isolation/mode: `with_transaction(db, transaction_mode mode, body)`.
  `transaction_mode{ isolation_level::read_committed|repeatable_read|serializable,
  read_only, deferrable }` (defaults: read_committed, false, false).
- Manual coroutine flow also exists: `co_await tr.begin()` / `begin(mode)`,
  `co_await tr.commit()`, `co_await tr.rollback()`,
  `savepoint/release_savepoint/rollback_savepoint(name)` (all yield
  `Reply<resultset>`; savepoint names must be non-empty, ≤63 chars,
  `[A-Za-z0-9_]`). The name is **quoted as a SQL identifier** (double-quoted,
  embedded `"` doubled) on **both** the coroutine and callback paths before it
  goes into the simple-query string, so a savepoint name can never inject SQL.
- A block lost with its session (the link lost, or `disconnect()` then `connect()`):
  the first string that ends a block before opening one -- a COMMIT / COMMIT AND CHAIN
  / END / PREPARE TRANSACTION anywhere in it, read as the server reads it -- is refused,
  never sent, once, on whatever session or server comes next; a BEGIN answered first
  ends that. `transaction block lost with its session; query rejected (nothing done in
  that block, the last one of the session, was committed)`, a `connection_error`; a
  `rollback()` goes out, told ok.
- A COMMIT / END / PREPARE TRANSACTION in flight when the session ends (sent, never
  answered) may have run on the server. The statement, the unit or the last stream whose
  end it was are told so: `error().sqlstate == sqlstate::transaction_resolution_unknown`
  (08007), "the transaction may have been committed (its outcome is unknown)". A string
  the server's FATAL answered is told that FATAL. In both cases the next COMMIT -- and a
  `rollback()` too -- is refused with 08007. But `BEGIN; ...; COMMIT` sent as one string on
  an idle session leaves no block: lost in flight, its doubt is told to it alone (08007),
  and the next COMMIT is sent. Never retry such a block blindly: read the data, or
  COMMIT/ROLLBACK PREPARED it.
- That refusal speaks of the last block of the session, the string in flight included:
  `COMMIT; BEGIN; ...` in flight leaves the BEGIN's, lost, the string itself told 08007. A
  string is read with standard_conforming_strings and the client encoding the session had
  reported when it was sent; where it never reported them, the answer is the one that
  promises less (08007). The rules: `readme/transaction.md`.

**Callback** — `begin(on_success, on_error, mode = {})`; chain on the inner
`transaction&` with `then` / `success` / `error`; commit is automatic on chain
completion, rollback automatic on any failure:

```cpp
db.begin(
    [](transaction& tr) {
        tr.execute("INSERT INTO t(v) VALUES (1)", discard_query, discard_error);
    },
    [](error::db_error const& e) { /* rolled back */ })
  .await();
```

### 3.5 Results / `as<T>()`

```cpp
results rs = r.result();                  // from Reply<resultset>, or the callback arg
for (auto row : rs) {
    int         id   = row["id"].as<int>();              // by name
    std::string name = row[1].as<std::string>();         // by index
}
rs.size();                 // row count   |  rs.empty()  | bool(rs) == has rows
rs.rows_affected();        // INSERT/UPDATE/DELETE count (use this for DML — bool(rs) is row-presence only)
rs.columns_size();         // column count
rs.json();                 // qb::json array (every value stringified)

// Tuple extraction:
std::string nm; int ag;
row.to(nm, ag);                                          // by position
row.to({"name", "age"}, nm, ag);                         // by column name

// Named extraction needs one name per target; too few names throw db_error
// before any target is changed. row.row_index() retains full row ordinals.

// NULL-safe read — non-optional as<T> on a NULL throws error::value_is_null:
auto maybe = row["middle_name"].as<std::optional<std::string>>();  // nullopt if NULL
if (row["middle_name"].is_null()) { /* ... */ }

// A present empty TEXT value stays optional{""}, not nullopt. For binary
// numeric columns, optional<T> uses the same OID-aware conversion as T.
```

**Ownership rule (critical):** `row` and `field` are non-owning views into the
parent `results`; they must not outlive it. The `results` passed to a **callback**
is a *borrowing* handle that does **not** extend lifetime — call
`rs.deep_snapshot()` to keep rows after the callback returns. Coroutine
`Reply<resultset>` already holds a `deep_snapshot()` (safe to keep).

### 3.6 Type mapping (incl. timestamptz → `qb::wall_time`)

C++ ⇄ PostgreSQL via `detail::type_mapping<T>` (OID for params) and
`detail::TypeConverter<T>` (binary/text codec). Key mappings:

| C++ type | PostgreSQL | `oid` |
|---|---|---|
| `bool` | boolean | 16 |
| `qb::pg::smallint` / `int16_t` | smallint | 21 |
| `qb::pg::integer` / `int32_t` | integer | 23 |
| `qb::pg::bigint` / `int64_t` | bigint | 20 |
| `float` / `double` | real / double precision | 700 / 701 |
| `std::string`, `std::string_view`, `const char*` | text/varchar/char | 25 |
| `qb::pg::bytea`, `std::vector<byte>` | bytea | 17 |
| `qb::uuid` | uuid | 2950 |
| `qb::json` / `qb::jsonb` | json / jsonb | 114 / 3802 |
| **`qb::wall_time`** | **timestamptz** | **1184** |

A signed integer is mapped by its width, whatever its name: `short`, `int`, `long` and `long long`
bind, read and fill an array on every platform. An unsigned one has no mapping: a compile error.

One-dimensional arrays decode as `std::vector<T>` or `std::vector<std::optional<T>>` for
`bool`, the integer and floating families, `std::string`, `qb::uuid`, `qb::wall_time`,
`qb::pg::detail::numeric`, `qb::json` and `qb::jsonb`. The last five use array OIDs
2951, 1185, 1231, 199 and 3807 respectively; prepared results request binary, while
simple-query results use the text array grammar. A SQL NULL element needs the optional
form; from a `const qb::json`, construct it explicitly (`std::optional<qb::json>(doc)`) —
with nlohmann 3.12, MSVC rejects the copy-initialisation, and `{doc, std::nullopt}` falls back
to `vector(count, value)`. A present JSON `null` remains a JSON value, distinct from an empty optional.
For array parameters, `to_text` quotes timestamp and JSON/JSONB elements and escapes quotes and backslashes.
The array parameter path already uses the scalar codec and its array OID; these result
converters do not change that binding contract. Typed vectors remain one-dimensional.
`results::json()` projects these binary arrays as PostgreSQL text literals, retaining lower
bounds and NULL elements. JSON/JSONB element text is copied without DOM conversion, so long
decimals and whitespace survive; JSONB version bytes are checked and removed per element.
The projection's temporary element views borrow the field only during rendering; the exported
JSON owns its strings. This does not add a public `std::vector<std::string_view>` array result
type. NUMERIC remains an owning decimal-string carrier. The projection writes a binary array's
literal in place, appending bounds and elements to one output string without a typed vector or
a string per element (Huly QB-1087). For `text[]`, `varchar[]`, `json[]` and `jsonb[]` it quotes only empty strings,
case-insensitive `NULL` and elements with ASCII whitespace or array syntax. In `{true,"null",NULL}`,
the first element is bare and the quotes distinguish JSON `null` from SQL NULL.
<!-- src: src/qbm/pgsql/resultset.cpp:469-594; src/qbm/pgsql/type_converter.cpp:883-956,1084-1107; src/qbm/pgsql/type_converter.h:1909-1953 -->

`qb::wall_time` parameters use UTC with `+00` and six digits for a fraction. In `results.json()`,
binary times and timestamps omit trailing fractional zeros, including in arrays.
<!-- src: src/qbm/pgsql/type_converter.cpp:425-443 -->

Binary JSON/JSONB decoding preserves JSON structure: `[[1,2]]` remains an array
of arrays. A pair-shaped array is never inferred to be an object.

For JSONB, `field.as<qb::jsonb>()` rejects a number that would change decimal
value in the nlohmann DOM; it throws `error::client_error`, including for a
nested number. To retain PostgreSQL's exact canonical JSONB text, call
`field.jsonb_text()` while the backing rows live or `field.jsonb_text_copy()` for
an owning string. A callback result is borrowed: snapshot it or copy the text
inside the callback before retaining either. Both methods validate SQL NULL,
OID, format and binary version. Canonical JSONB text may already differ from
the original input's spacing and key order.
A typed read may allocate a DOM prefix before a later numeric or syntax rejection.
Compatibility configurations retain the checked public parser; canonical-text access
avoids DOM construction. The API and ownership rules are unchanged.

```cpp
// WRITE a timestamptz parameter (qb::wall_time is a UTC instant on system_clock):
auto prepared = co_await db.prepare("ins_ev", "INSERT INTO ev(at) VALUES ($1)", {oid::timestamptz});
if (!prepared) co_return;
auto inserted = co_await db.execute("ins_ev", params{qb::wall_from_unix_seconds(1700000000)});
if (!inserted) co_return;

// READ a timestamptz column back:
qb::wall_time at = rs[0][0].as<qb::wall_time>();
```

- **`timestamptz` (OID 1184) maps to `qb::wall_time`**, round-tripped as integer
  microseconds. A `timestamp` column (OID 1114) also decodes into `qb::wall_time`
  via the identical wire layout.
  Direct cv/ref-qualified converter instantiations use the same binary decoder,
  including its raw/prefixed-buffer acceptance and malformed-length diagnostics.
- A timestamp `qb::wall_time` does not hold THROWS `error::client_error`, in both wire
  formats: `infinity`/`-infinity` on every platform, and a date past the clock, which with
  libstdc++ (nanoseconds) ends at 2262-04-11 -- `'9999-12-31'::timestamptz` throws on Linux.
  For a column that may hold one, SELECT `col::text` and read a `std::string`, or `col::date`
  and read a `qb::date` (every PostgreSQL date, 4714 BC to 5874897, on every platform; its own
  infinities throw too). `results.json()` writes all of them. Bind "no end" as the text
  `infinity` with `$1::text::timestamptz`.
- No conversion answers a default value: a text or a binary width that is not the type's throws
  `error::client_error`. A time of day is one PostgreSQL has, up to `24:00:00`. `interval` reads
  from binary and the default `postgres` text. For other styles use a prepared statement.
- The PostgreSQL wire epoch (int64 microseconds since 2000-01-01 UTC) is an
  **internal native encoding** inside the type layer; it is never surfaced as a
  `qb::duration`.
- `qb::duration` is the type for *timeouts* (connect / statement), not for
  timestamp column values.
- **FORBIDDEN — these retired types are NOT in this API; never emit them:**
  `qb::Timestamp`, `qb::Duration`, `qb::TimePoint`, `qb::UtcTimestamp`,
  `qb::LocalTimestamp`, `to_timestamp(`, `to_time_point(`. Old pgsql docs map
  TIMESTAMP to these — that mapping is wrong. Use `qb::wall_time` for
  timestamp/timestamptz and `qb::duration` for timeouts.
- Unmapped C++ types **fail to compile** for both `type_mapping` (`static_assert`)
  and `TypeConverter` (`static_assert`) — the generic OID-705 (unknown) fallback
  was removed. Add a `type_mapping<>` specialization (and `TypeConverter`
  `from_binary`/`to_binary`) for any new type. `to_binary` appends the int32 length,
  then the value; the buffer it is given for a parameter is empty.

### 3.7 Statement timeout

`set_timeout(qb::duration)` must be called **before** `begin()`; it emits
`SET LOCAL statement_timeout = N` (N in **milliseconds**, truncated) in the same
round-trip as each later BEGIN. COMMIT and ROLLBACK clear the local limit.
The connection keeps the setting until you change it. A zero/negative duration omits it. This is the server statement
timeout, **not** a socket idle timeout, and **not** the connect timeout.

```cpp
db.set_timeout(std::chrono::seconds{5});   // every later begin(), until changed
auto begun = co_await db.begin();
```

### 3.8 Error handling

- **Coroutine:** each awaited statement yields `Reply<T>`. Test with `if (reply)` /
  `reply.ok()`; read payload with `reply.result()`, failure with
  `reply.error()` (an `error::db_error`). `std::move(reply)`, and a temporary
  reply, give either away by value: `result()` a `T`, `error()` an `error::db_error`.
- **Callback:** pass an `error::db_error`-taking lambda; or after `await()`
  inspect the returned `status` (`if (st)`, `st.results()`, `st.error()`).
- **Exceptions** come from result decoding: `error::value_is_null` /
  `field_is_null` (non-optional read of a NULL — use `std::optional<T>`),
  `error::field_type_mismatch` (a binary column of a type `T` does not read: the
  sum of a `bigint` column is `numeric`, cast it `::bigint`). All library exceptions derive
  from `error::db_error : std::runtime_error`.
- **Classify programmatically** via the structured SQLSTATE enum, not strings:

```cpp
if (reply.error().sqlstate == qb::pg::sqlstate::unique_violation) { /* 23505 */ }
```

`db_error` carries `what()`, `severity`, `code` (SQLSTATE string), `detail`,
`sqlstate` (`qb::pg::sqlstate::code` enum). Exceptions thrown **inside** a user
callback are wrapped as `error::client_error`.

**Every field the server sent** (Huly QB-108): a server error keeps them all in a
shared `qb::pg::server_error_fields` (`db_error::server_fields()`, null for an error
the client raised), read through `std::string_view` accessors that are empty when
absent — `constraint_name()`, `table_name()`, `schema_name()`, `column_name()`,
`data_type_name()`, `hint()`, `position()`, `internal_query()`,
`internal_position()`, `where()`, `severity_nonlocalized()`, `file_name()`,
`line()`, `routine()`. The handler of a unique violation names the constraint:

```cpp
if (!r.ok() && r.error().sqlstate == qb::pg::sqlstate::unique_violation
    && r.error().constraint_name() == "users_email_key") { /* email taken */ }
```

**Notices** (`RAISE NOTICE`, warnings): `db.on_notice([](qb::pg::notice const &n) { ... })`
receives each one with the same fields (`qb::pg::notice` is `server_error_fields`), on
the connection's thread; it must not drive the connection, an exception escaping it is
contained. Without a handler a notice is only logged at INFO.

### 3.9 LISTEN / NOTIFY

Plain database: `notify` / `listen` / `unlisten` / `unlisten_all` (callback or
`co_await` → `Reply<void>`); incoming NOTIFY is only logged unless you set
`db.on_incoming_notify([](qb::pg::notification&& n){ ... })`.

Outbound `notify` quotes the channel as a SQL identifier and uses a dollar-quoted literal whose
first closing match follows each nonempty payload, including a suffix overlapping the closing
tag. It keeps backslashes and multibyte text literal under either `standard_conforming_strings`
setting.
The payload limit is exclusive and measured in bytes: 7,999 bytes are accepted, while
8,000 or more fail locally before SQL is queued. The failure is `error::client_error`
with the existing `code == "00000"`. The callback form invokes its error callback and
rethrows that error; the coroutine form returns a failed `Reply<void>`
(`src/qbm/pgsql/pg_notify_sql.cpp:92-108`, `src/qbm/pgsql/error.cpp:145-156`,
`src/qbm/pgsql/commands.h:1699-1717,2137-2139`).

For a queue-based consumer use the dedicated client:

```cpp
qb::pg::tcp::notify_co_consumer sub;                     // notify_cb_consumer: callback-only, no queue
qb::io::async::run_sync(sub.connect("tcp://user:secret@localhost:5432[mydb]"));

qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
    if (!co_await sub.listen("events")) co_return;
    while (auto n = co_await sub.receive()) {             // task<std::optional<notification>>
        if (n->kind == qb::pg::notification_kind::gap) {  // a hole: a reconnection, or an overflow (n->gap.lost)
            // resynchronise from the table -- the connection is ready, query it here
            continue;
        }
        // n->channel, n->payload, n->server_backend_pid
    }                                                    // nullopt once the connection is down
    co_return;
}());
```

`listen()` / `unlisten()` / `unlisten_all()` maintain the connection's listened set
(`listened_channels()`); every new session replays it before any other query
(Huly QB-111). PostgreSQL does not replay the NOTIFYs a session missed, so a
reconnection is a hole: when the new session is ready, `notify_co_consumer` puts a
gap marker in its stream (`kind == notification_kind::gap`, `gap.reason ==
qb::io::gap_reason::reconnect`) before the session's first notification, and
`notify_cb_consumer` calls `on_gap(qb::io::gap_info)` before its next `on_notify`.
A full co-consumer stream is a hole too: one marker (`overflow`, `gap.lost` drops).
The stream ends only at `down`. `disconnect()` ends the session: the set is
forgotten and a later `connect()` replays nothing. A `LISTEN` written as SQL is
not replayed. `notify_cb_consumer` has no queue: nothing is ever dropped (QB-1092).

`notification { int server_backend_pid; std::string channel; std::string payload;
notification_kind kind /* notify | gap */; qb::io::gap_info gap; }`.
Any connection can publish with `notify()`, including the consumer itself.

### 3.10 Bulk COPY, streaming, and out-of-band control

These live on `database` in `pgsql.h`. The COPY helpers return
`qb::io::async::task<Reply<T>>` while awaiting their one queued COPY command;
streaming helpers may chain operations. Both remain `co_await`-only and yield
`Reply<T>` rather than exposing a `pg_reply_awaiter<T>`.

**`copy_out(sql, sink)` — `COPY … TO STDOUT`, constant memory.** Runs a
`COPY … TO STDOUT` and delivers each `CopyData` chunk to `sink` **as it arrives**;
nothing is buffered into a result set, so arbitrarily large exports stream in
constant memory. The `string_view` is valid only during the call — copy what you
keep. `-> task<Reply<resultset>>`, `ok()` on success.

```cpp
std::string out;
co_await db.copy_out("COPY users TO STDOUT (FORMAT csv)",
                     [&](std::string_view chunk){ out.append(chunk); });
```

**`copy_in(sql, source)` / `copy_in(sql, data)` — `COPY … FROM STDIN`.** Feeds the
server `CopyData` from `source` (a `std::function<std::optional<std::string>()>`,
called until it returns `std::nullopt`, then `CopyDone`), or the convenience
overload sends one whole `std::string` payload. A throwing `source` aborts the
load with `CopyFail` and yields an error; the connection stays usable. Both
`-> task<Reply<resultset>>`, `ok()` carries the `COPY n` count.

```cpp
co_await db.copy_in("COPY t (id, v) FROM STDIN",
    [&]() -> std::optional<std::string> { return next_line(); });  // nullopt to finish
co_await db.copy_in("COPY t (id, v) FROM STDIN", "1\ta\n2\tb\n");   // whole-payload form
```

Only one COPY may be active on a connection. An overlapping `copy_in` or
`copy_out` returns a failed `Reply` without sending SQL or calling its source
or sink. Await completion before starting the next COPY. Destroying the awaiting
coroutine detaches its callback immediately while its command keeps the COPY
reservation until completion; a cancelled COPY IN fails if it later needs data.
If a source cancels its own awaiting coroutine, its returned chunk is discarded
and the client sends `CopyFail` without calling the source again.
COPY OUT keeps the invoked sink and its owned captures alive until return, even if it destroys
its own waiter or disconnects. Detached sinks receive no later chunk. Ordinary delivery borrows
the operation and callable without copying either shared owner; retention occurs only if
cancellation detaches the sink or completion releases the operation during the call. That
ownership stays in the operation's outermost sink invocation through nested calls until return.
Borrowed capture data still needs its own lifetime; command admission and reservation are unchanged.
_(src/qbm/pgsql/pgsql.h:3385-3415,3423-3440,4850-4867,6116-6124)_

> **`copy_in` is NOT constant-memory.** It drains the entire `source` into the
> output pipe synchronously (bounded only by the write-buffer ceiling). Only
> `copy_out` and `query_stream` are true constant-memory paths.

**`query_stream(sql, batch_size, on_row)` — server-side cursor, constant memory.**
Streams a large result through a server-side `CURSOR` (`DECLARE` / `FETCH`
`batch_size` rows per round trip), invoking `on_row(row)` per row; only one batch
is ever in memory. When the connection is idle it wraps its own transaction
(`BEGIN`/`COMMIT`, `ROLLBACK` on failure); when already `in_transaction()` it
declares the cursor in the caller's transaction and just closes the cursor: a stream that finds a block open -- at its
entry or at its own BEGIN's turn -- sends no BEGIN and is that block's guest (no seat among the streams). Every
statement of a stream -- DECLARE, FETCH, CLOSE, and for the streams' own block the last one out's COMMIT or ROLLBACK
and a destroyed frame's ROLLBACK -- goes out at its turn only while the client reads its block as not ended: no block
end counted since (a COMMIT, ROLLBACK, COMMIT AND CHAIN, a session's end), and, the streams' own, the connection's
record of the block not ended. Not sent: a DECLARE or FETCH fails the stream with `34000`, `what()` the client's
sentence with the rows delivered, `server_fields()` null; the others are dropped -- nothing of the streams reaches a
block another coroutine's string opened or chained. A cursor closed while its block lives (CLOSE ALL, ROLLBACK TO
SAVEPOINT) is the server's `34000`; no CLOSE follows. Not seen: `ROLLBACK AND CHAIN` later in a string, and for a guest
`ROLLBACK` then `BEGIN` later in a string -- the next FETCH fails that block (34000), the streams' COMMIT or ROLLBACK
ends it. `ROLLBACK TO SAVEPOINT s; BEGIN` in one string inside the streams' block reads as its end: nothing more of
the streams is sent.
An
`on_row` exception stops that stream and is rethrown once its cursor is closed; what
`on_row` returns is ignored (throw to stop). Alone in the streams' self-opened block
the stream is the last one out: the `ROLLBACK` is answered before the rethrow. With
other streams still in that block it is only marked failed, and the exception is
rethrown BEFORE the `ROLLBACK`, which the last stream to leave sends: in the `catch`
the block may still be open -- wait for every overlapping stream before relying on
its end (Huly QB-1284). In the caller's own transaction nothing is rolled back.
`batch_size` is clamped to ≥ 1. `-> task<Reply<void>>`.

```cpp
std::uint64_t n = 0;
co_await db.query_stream("SELECT * FROM huge", 1000, [&](auto row){ ++n; });
```

> **Overlapping streams SHARE the self-opened block.** Cursor names are unique per
> connection (`qb_stream_cursor_<n>`), so streams may overlap on one `database`. A
> session has one transaction: the first stream `BEGIN`s, later ones only join, and
> the last one out ends it — `COMMIT`, or `ROLLBACK` if ANY participant failed; the
> block ended before that end went out: the refusal (its session's end), 08007 (a
> COMMIT of it in flight), 34000 (another coroutine's ROLLBACK), never ok unless a
> COMMIT ended it —
> while the client reads that block as theirs (never a block another coroutine's
> string opened or chained). An earlier stream's `ok`: its rows delivered (its cursor
> closed, or gone with its session), never the block committed -- a COMMIT that fails is
> told to the last one out; after another stream's failure its `ok` says its own rows
> alone: test every stream's reply. A
> server error in one stream therefore aborts the block for the others that overlap
> it. Who enters a block -- your own `begin()`'s included --, what an abandoned block
> (a unit's, or the LAST stream's) leaves, and what a `begin()` meets in a block the
> library manages: readme/transaction.md, "One connection, one block".

**`cancel() -> bool` — out-of-band query cancellation.** Sends a PostgreSQL
`CancelRequest` on a short-lived **separate** connection (libpq `PQcancel`
style), using the backend PID + secret captured at connect. The in-flight query
on the main link fails with `sqlstate::query_canceled` (**57014**). Returns
`true` if the request was delivered, `false` if no backend key is known
(never connected) or the out-of-band socket failed — a `false` does **not** mean
the query survived.

> **`cancel()` blocks the calling thread.** Connect and send each get up to 2 s.
> A shorter positive `connect_timeout` limits each step. The cancel uses plaintext even
> when the main connection uses TLS. A server that requires TLS rejects it.

**`cancel_async() -> task<bool>` — the same request, non-blocking (Huly QB-113).**
`co_await db.cancel_async()` opens the out-of-band connection through the async
connector the session itself uses — plain `tcp::connect`, or the STARTTLS
connector with `postgres_ssl_negotiator` on a secure database (SSLRequest, the
server's `'S'`, the TLS handshake; a server that declines SSL fails the cancel,
never a plaintext fallback) — the coroutine suspended meanwhile, then writes
the 16 bytes without blocking. Same connect budget (`connect_timeout` capped at
2 s), same verdict (57014), same `false` = "not delivered". Fire it from a timer
coroutine, an actor, or a second connection's trigger; reach for `cancel()` only
where no coroutine can run.
During the packet write, a native TLS `WANT_READ` waits for readability alone;
otherwise native TLS and plain writes wait for writability. A custom secure transport
without native TLS state keeps the combined read/write fallback (`pgsql.h:6543-6554`).

**Connection introspection (all `[[nodiscard]]`, libpq-style):**

```cpp
bool t = db.in_transaction();          // true if backend is in a block ('T') or failed block ('E')
bool b = db.used_channel_binding();    // true iff this link's SCRAM-SHA-256-PLUS exchange finished, bound
std::optional<std::string_view> v = db.parameter_status("server_version");  // PQparameterStatus
int  ver = db.server_version();        // PQserverVersion, e.g. 160002 (16.2); 0 if unknown
int  pid = db.backend_pid();           // PQbackendPID; 0 if not connected
```

`parameter_status(key)` returns the server `ParameterStatus` report for keys like
`"server_version"`, `"server_encoding"`, `"client_encoding"`, `"TimeZone"`,
`"integer_datetimes"`, `"standard_conforming_strings"` — `std::nullopt` if the
server never sent it. The `string_view` is valid while the connection is alive.

### Snapshot metrics export (Huly QB-154)

Explicitly include `<qbm/pgsql/metrics.h>` and call
`qb::metrics::describe(snapshot, db.stats(), {{"connection", "catalog"}, {"core", "1"}})`
on the database's owner thread. It emits `qb_pgsql_<counter>_total` for all twelve
integer fields and gauge `qb_pgsql_last_query_duration_seconds`, without a hook or
new client work. The last value starts at zero (unobserved); do not reconstruct a
histogram from it. Use stable connection/core labels, never SQL/credentials. A
`Registry::add_source` callback is synchronous; retain its `source_handle` after
client members so it unregisters before their destruction. _(metrics.h:21)_

### 3.11 Observability: `stats()` and `on_query_complete` (Huly QB-115)

```cpp
qb::pg::stats s = db.stats();          // a snapshot, by value: monotonic since construction
// s.queries, s.errors, s.bytes_sent, s.bytes_received, s.notifications_received,
// s.notifications_dropped, s.prepared_hits, s.prepared_misses, s.prepared_evicted,
// s.reconnects, s.gaps (Huly QB-111), s.last_query_duration (qb::duration), then what came after
// 3.3.0, appended: s.prepared_replans (Huly QB-114)

db.on_query_complete([](qb::pg::query_info const &q) {    // one call per completed query
    // q.kind (qb::pg::query_kind), q.name, q.sql (string_views, valid during the call only),
    // q.duration, q.ok, q.error (const db_error*, null on success)
});
db.on_query_complete({});              // remove it
```

- **A query is one round trip** of the serial queue — `query_kind::simple`, `prepare`,
  `execute`, `begin`, `commit`, `rollback`, `savepoint`, `release_savepoint`,
  `rollback_savepoint`. The callback forms of `begin()` and `savepoint()` report distinct block and savepoint kinds.
  The coroutine forms, `with_transaction` and `query_stream` report these commands as `simple` with the text in `sql`.
  The inline `query(sql, args...)` is two (prepare of the unnamed
  statement, then execute). One that failed before it was sent — refused locally (an
  unknown statement name), or drained by a disconnect — counts as a query **and** an
  error, with a zero duration. A call refused at submission on a disconnected handle
  never entered the queue and is not counted (the coroutine and callback forms agree).
- **The hook** runs on the connection's thread as the query completes, before the
  query's own callback or awaiter. Keep it short; it must not drive the connection.
  `sql` may carry literal values (a password in `ALTER ROLE ... PASSWORD`): never log
  it raw. An exception escaping it is contained and logged.
- **Cost.** The counters are plain `std::uint64_t` adds; the duration takes one clock
  read per query on a busy connection (the ReadyForQuery instant ends one query and
  stamps the next). Without a hook a completion pays one predictable branch: the
  report is built out of line.
- Counts never reset: a reconnect keeps them. `bytes_*` count PostgreSQL protocol
  bytes (TLS framing excluded), the handshake included. `reconnects` counts the ready
  connections reached after a lost one, `gaps` the gap markers a notify consumer
  emitted (after a reconnection, or where its stream overflowed) — the names qbm-redis uses.

### 3.12 Reconnection: the contract (Huly QB-111)

A connection has a state (`qb::io::connection_state`, `<qb/io/reconnect.h>`): `idle` →
`connecting` → `handshaking` → `ready`; from `ready`, either `reconnecting` →
`handshaking` → `ready` (a run is armed and the server or the network took the link)
or `down` — terminal, `down_reason()` says why: `user`, `peer`, `protocol`,
`retries_exhausted`, `handshake_refused`. `is_connected()` is `state() == ready`.

```cpp
using namespace std::chrono_literals;
qb::pg::tcp::database db;
db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_initial_delay(100ms).with_max_delay(5s));
db.set_handshake([](qb::pg::handshake_session &hs) -> qb::io::async::task<bool> {
    // Runs on EVERY new session, before it is ready: what the session needs.
    if (!(co_await hs.execute("SET search_path TO app")).ok())
        co_return false;                                   // refuses: down(handshake_refused)
    co_return (co_await hs.prepare("user_by_id", "SELECT name FROM users WHERE id = $1")).ok();
});
db.on_connected([] { /* ready: the first connection, and after every reconnection */ });
db.on_disconnected([](qb::io::down_reason) { /* a ready connection was lost (user/peer/protocol) */ });
db.on_down([](qb::io::down_reason) { /* terminal */ });
if (!co_await db.connect(dsn)) { /* db.down_reason(), db.error() */ }
```

- **Work outside `ready` is refused** (`connection is not established`), as before
  (Huly QB-917) — qbm-redis holds it instead. Only the hook's
  `qb::pg::handshake_session` queues while the session is not ready; a copy kept past
  its handshake fails with `"handshake over"`.
- **A refusal is terminal**: SQLSTATE class 28 (credentials, authorization) or 3D000
  (no such database), a SCRAM server proof that does not verify, a server that asks for
  SCRAM when no password is configured, an authentication the
  client does not implement (GSSAPI, SSPI, Kerberos V5, an SCM credential, a SASL
  mechanism other than SCRAM-SHA-256), SCRAM-SHA-256-PLUS offered on a TLS link that
  gives no end-point hash (no server certificate, one signed Ed25519 -- a signature
  with no digest of its own: over TLS, a PostgreSQL server presenting one cannot be
  authenticated with SCRAM by this client under the default `channel_binding`;
  `channel_binding_mode::disable` reaches it --, or one whose
  signature digest cannot be computed: the peer's choice on an unverified link; never
  answered `n` or `y` there) or on a link that is not TLS (libpq's rule), or the hook returning
  `false` / throwing — `down(handshake_refused)`, never retried. Any other startup
  failure, a lost link or a handshake past the attempt's deadline is one more attempt,
  each ending with an error of its own: the server's error that ended it -- a startup it
  failed (53300, 57P03), a FATAL of the handshake (the attempt is over whatever the hook
  says; one read with the startup's ReadyForQuery: no hook runs), a LISTEN replay it
  failed -- stays in `error()`, SQLSTATE and message, never the loss of the link that
  follows; a link closed before any answer reads `database disconnected`; an ERROR the
  hook went on after ended nothing (the loss); an authentication request once the
  startup is settled ends the link (`protocol`), `error()` reading the loss. A message the
  protocol does not allow during the authentication is one more attempt, its words ending
  "a protocol violation": a request that is not the exchange's own once the client-first
  left (nothing answered), a second AuthenticationSASL, a continuation with no client-first,
  a second final after one that verified, an AuthenticationSASL naming no mechanism, any
  request but AuthenticationOk after an answered password request. A method `require_auth`
  forbids ends the run for every request and in every state, an AuthenticationSASL's
  method being the mechanisms it names. A run that
  spends its policy (`connect_with_retry()`, an armed run) ends
  `down(retries_exhausted)` with `error()` = `reconnection attempts exhausted -- the
  last attempt: <its error>` (` (SQLSTATE <code>)` for a server's), the words alone
  for `connect_with_retry()` of zero attempts; an armed run of zero attempts after a
  ready link's loss: `... -- the policy allows none; the session ended with: <why>`.
- **In-flight work fails once** when a ready link drops (the server's reason, or
  `database disconnected`) and is never replayed: re-issue it after `on_connected`.
  `error()` reads the loss -- or the FATAL that ended the session (57P01, 57P05,
  25P03), kept in `on_disconnected` and once `down`, a root `await()` before the loss
  included.
- **`disconnect()` is terminal** whatever the policy, and ends the session: the listened
  set is forgotten; a later `connect()` is a fresh session (no replay, no gap).
  Ending a ready session or a handshake (before AuthenticationOk too), it leaves
  `error()` reading `database disconnected by client` -- from a completion callback as
  outside one, whatever error that callback was handed or an earlier query left (the
  callback's own argument is a copy, never `error()` itself: it keeps what it said) --,
  unless the server's error had already ended the session (a FATAL read, a LISTEN
  replay it failed): that error stays, the server having ended the session first. It
  is the last word once the teardown and the drain are over: a drained failure
  callback that submits again (refused: the handle is down) or a `.then()` that
  disconnects then throws does not replace it. With no session to end -- the
  connection already `down`, a run between two attempts -- `error()` keeps what it
  holds; an attempt ended while its transport is still being made (TCP, SSLRequest,
  TLS handshake), with no error of its own yet -- `error()` reading nothing, or what
  an earlier `connect()` left: `connect()` does not reset `error()` --, reads
  `database disconnected by client` too. A link the peer closes under a failure callback
  of `disconnect()` is still the client's end (`user`, no run). A lost link has the same
  last word after its own drain: `error()` and the hooks read the loss (the server's
  FATAL, else `database disconnected`), not a drained callback's refused push; an
  attempt that ended since (a `connect()` begun there, the reconnection run) keeps its
  error. One rule: `error()` is the connection's own events' (a query failure reported
  by server or client, a loss, a `disconnect()`, an attempt's or a run's end); a
  callback's pushes or throws are undone at a session's end (before each drained
  callback, a fluent `.error()` included, and around each hook; by `disconnect()` only
  where it ends something: idle or `down`, a refused statement keeps its refusal), its
  `connect()` / `disconnect()` count. An error callback that throws never leaves a
  session half ended, and nothing it throws leaves `disconnect()`: `disconnect()` and a
  loss both contain it and log it (3.4, Huly QB-1284: no `try` around `disconnect()` sees
  a callback's exception); a
  refusal's callback that throws under a handler of the read dispatch sends nothing
  more: the link ends where the exception reaches qb-io, and under `on_notify` /
  `on_notice`, which contain it, the session goes on and its queue leaves when the
  handler returns (a refusal reached there that throws too is contained and logged).
  The handshake hook is cancelled (its coroutine destroyed where it waits, from the
  loop, never while it executes on the thread's scheduler; resumed first by its own
  query's failure) by its link's loss, its attempt's deadline, a `disconnect()` or the
  destruction; it goes with a destroyed run and is never started once its attempt ended;
  a hook let go may still be alive while the next attempt's hook runs. Only
  `on_connected`, the policy's `on_retry` and `on_down` ending a `connect()` /
  `connect_with_retry()` / run that did not reach `ready` may destroy the connection,
  and only with no callback of it on the stack under them (touch nothing the hook
  captured afterwards: its closure goes with it; an `await()` pumping on it returns
  false at once);
  every other callback and hook must not (completion callbacks, `on_disconnected`,
  `on_down` at a loss or a `disconnect()`, `on_notice`, `on_query_complete`, the
  handshake hook, a notify consumer's callbacks and hooks): qb-io's dispatch or the
  connection reads it after them -- defer it past the callback (qb-io's `async::defer`)
  and let nothing run the loop until every callback and hook of the connection on the
  stack has returned (the drain, the teardown, its hooks). A callback may OWN the last
  reference (`db->execute(sql, [db](auto &&...) {}, qb::pg::discard_error)`): told from
  the loop, it ends in the same pass, after the pass's other handlers, before what
  `async::defer` queued and before `await()` returns (at once when trivially destructible), as
  does a hook, a policy, a sink or a source a callback replaces; told inside a call of the
  program's (`disconnect()`, a refused `execute()`, a setter), it is that call's last step:
  touch nothing of the connection after it, chain nothing on it (3.4, Huly QB-1351).
  `await()` (on the connection or a block): its `status` is the first failure written on
  the awaiting NODE during its window (per node: an `await()` reports its node's
  outcome, and never changes a node below the root -- a failed block is rolled back,
  awaited or not), recorded when written -- a later refusal, install, session start or
  nested `await()` in the same turn never replaces it or turns it into success; a
  session's end (on every frame) and a statement's ERROR are recorded before any
  callback runs; a callback that threw, its error --, else, with nothing queued at
  entry, a failure found there not reported yet (its text the connection's word then,
  or, that word holding no cause, the first cause found since the result was made true
  -- reported once; that cause lives exactly as long as the false result it explains,
  cleared where the result is made true and nowhere else: `prepare_reconnect()` and a
  session's `ready` clear it, a reconnection run's new link keeps it; with work queued at
  entry, a failure written in the loop is reported by none, `error()` reset, as 3.3.0 --
  one written by the program's own call outside the loop's run, a statement refused at its
  turn in `execute()`, is reported by the `await()` chained on that call whatever is
  queued: 3.3.0 said ok when its callback queued more; another call before that `await()`
  (`execute(a).execute(b).await()` is two calls), a turn of the loop, or the core's next
  event handler or tick callback makes it an earlier operation's, and one written while the loop runs -- a coroutine, a timer, a deferred
  call, a callback -- is told to its own caller only, as 3.3.0); never a success for a failure recorded on that node (a savepoint's recovery is
  none). If what it waits on is destroyed meanwhile (a hook destroying the connection, a
  block awaited outside its callbacks completing), it returns at once: false `the
  connection was destroyed while this await() waited`, or the block's outcome (the first
  failure of its subtree, the failing statement's error; its statements', not its
  COMMIT's; no rows; its COMMIT/ROLLBACK still queued, which an `await()` on the
  connection waits for and reports). A block reference dangles once the block completed
  (a failed one stays valid until its ROLLBACK is answered). Every statement has one
  outcome: one queued on a failed block or savepoint, or under a statement's callback
  after one that failed, is not sent, its error callback told (`not sent: ...`), a
  coroutine awaiting it resumed -- a completed query (`on_query_complete`, `stats()`),
  told again at once if its callback queues again on the failed handle, told `... has
  ended, rolled back` once the kept block's ROLLBACK is answered (the handle gone; on a
  kept savepoint, `not sent: the savepoint it was queued in was rolled back`); a
  callback that throws sends nothing it queued, at any level -- one rule: a node whose
  result goes false (its callback threw, a statement it queued failed, a `.then()` on it
  threw) refuses what it queued; `prepare_reconnect()` makes the result true (a new
  attempt owes nothing); what must run after a failure is queued on the connection, not
  on the failed handle; at a session's end, a kept failed block's statements are told
  the connection's word. The cause is recorded on every node a failure fails (up to the
  first savepoint) and kept in their `error()`. A COMMIT / END / PREPARE TRANSACTION
  answered ROLLBACK is a failure, 25P02 -- the query's first statement, past comments
  (`commit()`, `execute("COMMIT")` / `END`, a prepared COMMIT / END by name, a block's
  COMMIT, a stream's shared block); a string reports its first statement's answer, what
  follows ran after it; an inline `query("COMMIT", arg)` in a failed transaction gets
  the server's 25P02 at Bind and the block stays open; `in_transaction()` /
  `in_failed_transaction()` know the status at the answer; a `with_transaction` (and a stream's own block) decides on
  the record of ITS block, after every statement queued before it has had its ReadyForQuery: open, COMMIT; failed,
  ROLLBACK and 25P02; ended by the body with a statement the server accepted (COMMIT, ROLLBACK, PREPARE TRANSACTION),
  the body's success; ended against it, the server's error; after a failed COMMIT, ROLLBACK only if its ReadyForQuery
  said `E`; a wrapper destroyed mid-block leaves the block to the connection, which rolls it back by the same rule. A
  savepoint rolled back to reports why
  and runs its fluent `.error()`, not its `.then()`, though the enclosing block may
  commit. On the connection it leaves `error()`/result as found from the connection's
  drain or a hook/callback while not `ready`; the connection's word at return if a
  session (a live link) ended while it waited (the new attempt's, `unknown error`, once
  its link is installed); as the connection left it if a session began meanwhile;
  `error()` as found if made while not `ready`; else resets both, as 3.3.0. A word put
  back keeps its reported mark. A refused `await()` (under a completion callback or a
  read-dispatch handler, work queued) cancels nothing: the work runs; do not resubmit. A
  session begins at `ready`: result true, `error()` neutral (a failed statement skips
  later top-level `.then()` until an `await()`, within the session). A
  database destroyed runs
  no callback of its queued
  work. A run whose awaiting coroutine is destroyed leaves `connecting` (or
  `handshaking`) until a `disconnect()`.
- **Per-session state dies with the backend** — prepared statements, `SET`s, temp
  tables: re-create what every session needs in the hook.
- `connect_with_retry(policy)` makes the policy's attempts up front (its DSN-first form
  copies the string at the call: `auto run = db.connect_with_retry(host + tail, policy);`
  awaited later is well defined -- Huly QB-1284);
  `qb::pg::RetryPolicy` is `qb::io::reconnect_policy` (`max_attempts`, `initial_delay`,
  `max_delay`, `multiplier`, `jitter`, `connect_timeout`, `on_retry`). A `disconnect()`
  (or the connection's destruction) while a run waits between two attempts ends that
  wait: the run answers `false` at the caller's next loop pass, not after its back-off.
  So does an attempt whose transport is still being made (TCP, SSLRequest, TLS): its
  `connect()` answers at the next pass.

---

## 4. Invariants

- One `database` lives on one I/O thread; one serial wire stream. Don't block the
  loop in a callback/coroutine except via `co_await`.
- `connect()` is an awaiter — `co_await` or `run_sync` it; a discarded
  `db.connect(...)` does nothing. There is no blocking `connect()` and no
  `connect` callback overload.
- After `disconnect()` (terminal: `down(user)`, no reconnection run, the listened set
  forgotten), ordinary `connect()` on the **same** object opens a fresh socket and
  handshake, clearing stale I/O buffers and protocols and the per-backend state: the new
  session starts with an empty prepared-statement cache (prepare again after a reconnect,
  or in the `set_handshake()` hook). `prepare_reconnect()` is optional, to close the old
  fd early; drain or fail pending queries first.
  If `disconnect()` runs inside one of that connection's
  query or fluent `.then` / `.error` callbacks, queued failures run just after
  the callback returns; new callback commands fail once with a connection error
  and coroutine calls return failed replies meanwhile. A `connect()` begun in a
  completion callback of the connection -- a query's, a fluent `.then` / `.error`, the
  failure callback of drained work, an error callback of a lost link, whoever called
  it (not the error callback of a query refused at once on a connection that is not
  ready: nothing of the connection runs under it, a connect awaited there goes
  through) -- installs its link only once the callback has returned and the old link's
  teardown is over (3.4): no link and no session under such a callback. BEGIN the
  connect there (spawn it), never AWAIT it to its end (`run_sync(db.connect())`): the
  wait is bounded by the attempt's `connect_timeout`, at which it answers `false`
  (`connection timeout: a completion callback of this connection had not returned at
  the attempt's deadline`), no StartupMessage sent. That deadline is ONE deadline for
  the whole attempt -- transport, wait and handshake, counted from the moment the
  attempt is accepted, never started again for a step (3.4, Huly QB-1284) --;
  an expired wait is a failed attempt -- `down(peer)` for a `connect()` or an adoption,
  one more attempt for a run --, and the transport it held idle may have been closed by
  the server meanwhile. A completion callback must not destroy its `Database`, and may own it: let it own the last
  reference, or call `disconnect()` and destroy the database once the callback has returned. A Debug build stops where
  a callback destroys it directly, and says so (3.4, Huly QB-1363). The queue
  does not advance under a completion callback either, and `prepare_reconnect()` does
  nothing there, nor while a link is still installed. An error callback of a lost link
  that calls `disconnect()` or `connect()` owns the connection, as the `on_disconnected`
  hook does: no reconnection run after its `disconnect()`, no `down` (and no `on_down`)
  after its `connect()`.
- On a lost connection the disconnect handler calls `fail_all_pending(...)`, so
  every queued query and sub-transaction resumes its awaiter with an error
  instead of hanging; each drained query is counted in `stats()` and reported to
  an `on_query_complete` hook first.
- Prepared-statement parameters are always **binary**; `params` serialization
  must match the declared OID's binary input. Each bind value is length-prefixed
  by a signed int32, so a single parameter ≥ 2 GiB is **rejected** (throws
  `std::length_error`, naming it: `parameter $3 is longer than ...`) rather than
  truncated — the wire length would otherwise wrap and desynchronize the stream.
- A bound value may hold null bytes: its length goes with it. A **text of the
  protocol** may not -- a query, a statement or its name, a savepoint's name, a
  channel, a `notify` payload, the user, the database, a startup option, a password
  sent as text: the operation fails with a `client_error` that names it, nothing is
  sent, and the session goes on (a connection is refused, and not retried).
- `set_timeout` applies to **every later** `begin()`. Call `set_timeout(qb::duration::zero())` to stop it.
- **No nested transactions.** `with_transaction` on a connection already inside a
  block fails fast with a `client_error` (PostgreSQL has one transaction per
  session and would silently flatten the nesting, losing isolation). Use
  savepoints to nest units of work.
- TLS verification is **off by default** (`ssl_verify = ssl_verify_mode::none`):
  the channel is encrypted but the server certificate is unverified (a one-time
  warning is logged). SCRAM-SHA-256 still mutually authenticates the server; it
  is the TLS channel and non-SCRAM auth that are exposed. Set `ssl_verify =
  ssl_verify_mode::full` on a `connection_options` and pass it to
  `connect(connection_options)` for chain and hostname checks. You can also append
  `?ssl_verify=full` after the database name in the DSN. There is no libpq `sslmode` string parsing — the level is the
  `ssl_verify` field.
- A `database` destroyed is NOT disconnected: the queries in flight and queued are
  discarded with it and none of their callbacks runs (`disconnect()` first, to fail
  them); the socket closes with the object. The destructor asks nothing of the thread's
  event loop, so a database kept in static storage -- destroyed after the loop at process
  exit -- ends cleanly, a reconnection policy armed or not: the server reads a clean end
  of stream (a TCP reset only when bytes it sent are still unread), and a coroutine
  parked on a query was destroyed with the loop and is not
  resumed (QB-1246).
- `Transaction` (and `database`) is non-copyable and non-movable; hold by
  pointer/reference.
- `results` is a `shared_ptr<const result_impl>` (cheap to copy); `row`/`field`
  are non-owning views — never outlive their `results`. Callback `results` are
  borrowing; `deep_snapshot()` to retain.

---

## 5. Gotchas

- **DSN database name is in `[brackets]`:** `...:5432[mydb]`, not `.../mydb`.
- **Scheme does not pick TLS.** Transport is the alias (`tcp::database` vs
  `tcp::ssl::database`), a compile-time choice. `ssl://` in a string on a
  `tcp::database` does **not** enable TLS; `tcp://` on a `tcp::ssl::database`
  still negotiates TLS.
- **`tcp::ssl::database` only exists when `QB_HAS_SSL` is defined** (OpenSSL
  found). Guard SSL code with `#ifdef QB_HAS_SSL`.
- **Callbacks only enqueue.** Nothing reaches the wire until `run_once()` /
  `run()` / `await()` runs on the connection's thread (an actor's tick does it).
- **`bool(results)` ≠ DML success.** It reports row-presence; an INSERT/UPDATE/
  DELETE that returns no rows is falsy. Use `rows_affected()`.
- **Borrowing results.** Using `row`/`field` after a callback returns is UB
  unless you took `deep_snapshot()`. Coroutine `Reply<resultset>` is already a
  snapshot.
- **NULL read throws.** `field.as<T>()` on a NULL non-optional `T` throws
  `error::value_is_null`. Read as `std::optional<T>` or check `is_null()`.
- **`results.json()` stringifies every present cell** — numbers/bools become JSON
  strings, not native JSON types. Binary scalars are decoded by OID; JSONB keeps
  PostgreSQL's canonical text exactly, including long decimals and array shape.
  BYTEA uses `\x` hex, SQL NULL becomes JSON null and supported binary arrays retain
  up to six dimensions and NULL elements. If any lower bound differs from 1,
  all bounds precede the literal (`[1:2][0:1]={{1,NULL},{3,4}}`). Unsupported binary OIDs throw.
  Each exported row owns its values and moves into the output array; repeated exports preserve the source. <!-- src: src/qbm/pgsql/resultset.cpp:691-706 -->
- **`execute_file` / `prepare_file` read the file synchronously** (blocking) on
  the I/O thread.
- **Never use the retired time tokens** (§3.6). `timestamptz`/`timestamp` →
  `qb::wall_time`; timeouts → `qb::duration`.
- **COPY uses the dedicated helpers** (§3.10): `copy_out` for `COPY … TO STDOUT`,
  `copy_in` for `COPY … FROM STDIN`. Issuing a `COPY … FROM STDIN` via plain
  `execute`/`query` (no `copy_in()` source registered) makes the `CopyInResponse`
  surface a `client_error`.
- **`copy_in` is not constant-memory** (it drains the whole source into the
  output pipe); only `copy_out` and `query_stream` stream in constant memory.
- **Overlapping `query_stream` calls share one transaction** (§3.10). They do not
  each get their own: last one out commits, and rolls back if any of them failed --
  into their own block only, never one another coroutine's string opened or chained.
  A stream started while your own `begin()` is in flight is that block's guest: it
  neither opens nor ends a block.
- **`cancel()` blocks** during connect and send. Use `cancel_async()` on the event loop.
  It negotiates TLS on a secure database.
- **A multi-statement simple query yields ONE `results`.** Same-shape statements
  merge (rows concatenated under the last statement's columns); a statement of a
  different shape after rows were collected fails the query with a
  `client_error`. One `execute` per statement when you need one result set each.

---

## 6. Build / integration

```cmake
add_subdirectory(qb)                                   # framework first (sets QB_FOUND)
qb_load_modules("${CMAKE_CURRENT_SOURCE_DIR}/qbm")     # discovers qbm modules
target_link_libraries(your_app PRIVATE qbm::pgsql)     # links qb::core PUBLIC, qb::io transitively
```

```cpp
#include <qbm/pgsql/pgsql.h>   // connection, transactions, Reply, with_transaction, types, discards
```

Compiled library (18 TUs; STATIC by default, SHARED when
`QB_BUILD_SHARED_LIBS`/`BUILD_SHARED_LIBS` is set), alias `qbm::pgsql`, C++20
default / C++23 selectable via `QB_CXX_STANDARD`. SSL transport follows framework-wide
`QB_HAS_SSL` (auto-detected from OpenSSL) — no per-module SSL toggle. The
module's `CMakeLists.txt` guards on `QB_FOUND`, so `add_subdirectory(qb)` must
come first.
