# Query execution

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

Run simple queries, extended (prepared) queries, SQL files, and `LISTEN`/`NOTIFY` against a `qb::pg::tcp::database` (or
`qb::pg::tcp::ssl::database` on an OpenSSL build), using either the coroutine or the callback overload of each
SQL-facing operation.

**Prerequisites:** [connection.md](./connection.md) (open a connection first) — **See also:
** [transaction.md](./transaction.md), [results.md](./results.md), [types.md](./types.md), [error_handling.md](./error_handling.md)

**Include:** `#include <qbm/pgsql/pgsql.h>` — public surface is in namespace `qb::pg`.

`qbm-pgsql` is a compiled library (static or shared, `qbm::pgsql`); link it with `target_link_libraries(app PRIVATE qbm::pgsql)`.
It is not header-only.

---

## Ordered async (callbacks)

A queued statement returns `Transaction&`. The event loop sends it and delivers its answer. A file error is
synchronous. `execute_file` and `prepare_file` call `on_error` **during the call**, then throw the same
`error::query_error`. A refused allocation throws `std::bad_alloc` without calling `on_error`.

| Where the `database` lives | What turns the loop | What you call |
|:---|:---|:---|
| Inside an actor | the owning `VirtualCore`, once per pass, before it dispatches your handlers | **nothing** |
| A `main()`, a test, a CLI | nobody until you say so | `qb::io::async::run()` / `run_once()`, or **`Transaction::await()`** |

`await()` is a *synchronous drain*: it spins the loop until the reply queue empties, so it belongs only on the second
row. Inside an actor handler it stops the `VirtualCore` — every other actor on that core with it —
see [actors.md](./actors.md#callbacks-inside-an-actor). See [transaction.md](./transaction.md) for the `status` snapshot
`await()` gives you.

**What a statement keeps of its callbacks.**
The statement owns its callback until it has been called: a temporary is moved in, one given by name is copied, and
`std::ref(callback)` shares yours, to be kept alive until it has been called. A name whose copy may not be the same
callable does not compile, and the message says what to write. `std::move(callback)` or `std::ref(callback)` for a
type that does not copy, a `std::function`, a `mutable` lambda with a capture or an object whose call operator is not
const; `std::ref(callback)` for a polymorphic class that is not `final`, a CRTP base or a class that shares itself.

A const name is called as const. A function given by name stays a function reference. If the copy throws, the call
propagates the exception and queues nothing. As in 3.3.0, moving a base reference into a statement takes only the
base.

As in 3.3.0, `listen`, `unlisten` and `unlisten_all` always copy a named success callback as `std::decay_t`, without
its const qualification. Move a success callback that cannot be copied or share it with `std::ref(callback)`. Their
error callbacks follow the rule for `execute`.

The callback is destroyed with its statement when answered, refused or dropped with the connection. Destruction waits
for calls on the connection to return because a callback may own the [connection](./connection.md). `execute_file`,
`prepare_file`, `notify`, `listen` and `unlisten` report file or channel errors to the error callback. Exceptions from
copying a callable propagate directly.
<!-- src: src/qbm/pgsql/commands.h:48-55,1242-1253 -->

---

## `execute` callback SFINAE

From [`src/qbm/pgsql/commands.h`](../src/qbm/pgsql/commands.h) **`Transaction::execute(expr, on_success, on_error)`**:

| Your success lambda           | Command object    | Use case                                                                |
|:------------------------------|:------------------|:------------------------------------------------------------------------|
| **`(Transaction&, results)`** | **`ResultQuery`** | **`SELECT`** / any statement that returns rows you read in the callback |
| **`(Transaction&)`** only     | **`Query`**       | Fire-and-forget or you read side effects elsewhere                      |

The overload selects the command type from your lambda's arity via `if constexpr (std::is_invocable_v<...>)`
([`commands.h`](../src/qbm/pgsql/commands.h)). Only these two arities are valid; any other success
signature stops compilation at the `execute` call; no command is silently omitted. The same check applies to
prepared `execute(name, params, ...)`.
<!-- src: src/qbm/pgsql/commands.h:1373-1384,1473-1484 -->

**Coroutine:** only **`co_await execute(expr)`** → **`Reply<resultset>`**; no SFINAE split (always a resultset
payload, possibly empty). Check **`reply.ok()`** before **`reply.result()`**.

---

## Protocol paths (wire)

| API                                     | Typical wire path             | Notes                                                                    |
|:----------------------------------------|:------------------------------|:-------------------------------------------------------------------------|
| **`execute("SELECT …")`**               | Simple query (**Q**)          | Server often returns **text** columns — [types.md](./types.md).          |
| **`prepare` + `execute(name, params)`** | Parse, Describe, Sync then Bind, Execute, Sync | Parameters **binary**; result formats from OID heuristics.               |
| **`LISTEN` / `NOTIFY` / `UNLISTEN`**    | Simple query                  | Payload/channel safety: [`src/qbm/pgsql/pg_notify_sql.h`](../src/qbm/pgsql/pg_notify_sql.h). |

One connection = **one serial** stream ([`transaction.cpp`](../src/qbm/pgsql/transaction.cpp) **`_queries`** queue).

The extended (prepared) path on the wire:

```mermaid
sequenceDiagram
    participant C as client (qb::pg)
    participant S as PostgreSQL server
    C->>S: Parse (name, SQL, param OIDs) · Describe · Sync
    S-->>C: ParseComplete · ParameterDescription · RowDescription or NoData · ReadyForQuery
    C->>S: Bind (params, binary)
    C->>S: Execute · Sync
    S-->>C: BindComplete
    loop each row
        S-->>C: DataRow
    end
    S-->>C: CommandComplete · ReadyForQuery
    Note over C: decoded into qb::pg::results<br/>field.as<T>() · std::optional<T> for NULL
```

---

## Simple SQL (no prior `prepare`)

**Coroutine**

```cpp
auto r = co_await db.execute("SELECT version()");
if (!r.ok())
    co_return;
qb::pg::results rows = std::move(r).result();
```

**Callback — with rowset**

```cpp
db.execute(
    "SELECT id, name FROM users WHERE id = 1",
    [](qb::pg::transaction& tr, qb::pg::results rs) {
        (void)tr;
        for (auto const& row : rs)
            (void)row["id"].as<int>();
    },
    [](qb::pg::error::db_error const&) {});
```

**Callback — no rowset**

```cpp
db.execute("NOTIFY chan, 'x'", [](qb::pg::transaction&) {}, [](qb::pg::error::db_error const&) {});
```

**`query(sql)`** is the coroutine simple-query entry point — it returns the same
**`pg_reply_awaiter<resultset>`** as **`co_await execute(sql)`** ([`transaction.h`](../src/qbm/pgsql/transaction.h)). There is no
callback
**`query`** overload; use **`execute(sql, cb, err)`** for the callback path.

**Blocking:** **`qb::io::async::run_sync(db.execute("SELECT 1"))`** — no **`.await()`** on **`pg_reply_awaiter`**.

**A call that throws.** Every call that queues something — `execute`, `prepare`, `begin`, `savepoint`, `then`, `listen`,
`copy_in`, awaited or not — may be refused the memory of its command or of its message. It throws `std::bad_alloc` and
leaves the session as it was before the call: nothing of it is queued, none of its callbacks is called, no COPY is
active, no prepared statement is evicted, and the next statement goes out. What the error callback of a statement
refused in the call queues was taken by a call that returned: where its message is refused too, that statement is tried
again, then told the shared allocation error, whose text is `std::bad_alloc{}.what()`. When memory is refused while
`execute_file` or `prepare_file` reads a file, the call or `co_await` throws `std::bad_alloc` without calling
`on_error` (Huly QB-1284).

---

## Prepared statements

**Storage:** **`PreparedQueryStorage`** LRU in [`src/qbm/pgsql/queries.h`](../src/qbm/pgsql/queries.h).
Copying a storage value keeps an independent LRU order, and self-move assignment preserves it. A const `get()` still promotes the accessed query.

**Bound and eviction.** The cache holds 100 statements unless `db.prepared_cache_capacity(n)` says otherwise
(`0` restores the default). A Parse that needs a slot in a full cache evicts the least recently used statement
as it is written, and a protocol `Close` message for that statement goes out in front of the Parse in the same
message: the backend never holds more named statements than the cache, and no round trip is added. A smaller
capacity evicts at once; the Closes it owes ride the next Parse or Bind. Executing an evicted name fails
client-side with a `client_error` (the log names the statement) without touching the wire; prepare it again — the name is free on the server.
The unnamed statement of `query(sql, args...)` takes one slot and is never closed: the next unnamed Parse
replaces it (Huly QB-207).

**A stale cached plan.** A DDL that changes a statement's result columns -- `ALTER TABLE ... ADD COLUMN` under a
`SELECT *`, a column whose type changes -- makes PostgreSQL refuse every later Bind of it with SQLSTATE 0A000
(`cached plan must not change result type`, routine `RevalidateCachedQuery`). The client marks the statement and
re-prepares it before binding it again: `Close('S')` + `Parse` + `Describe('S')` + `Sync`, one round trip, and the
Bind then asks the result formats of the NEW columns. The execution whose Bind was refused is retried once, and the
caller sees only its result, when it ran outside a transaction block: the server refused it at Bind, before executing
it, and the implicit transaction it ran in ended with the error. Inside a block the 0A000 reaches the caller -- the
block is aborted; an execution sent while the block is still failed is bound as it is and gets the server's 25P02;
and the first execution once the block is live again, after the `ROLLBACK` or a `ROLLBACK TO SAVEPOINT`, re-prepares
the statement first. Only a refused Bind is the statement's stale plan: the server sends BindComplete once that plan
is valid, so a 0A000 after it was raised by the execution -- a function that `EXECUTE`s a SQL-level prepared
statement, with or without rows before it. That one is the caller's error: nothing is replayed (the execution may
have done what a rollback does not undo, a sequence's `nextval`, and a replay would deliver its rows twice),
re-prepared or marked. The routine field alone identifies the case (the message is localized, and 0A000 is any
unsupported feature). A re-preparation that fails fails the execution with its own error; `stats().prepared_replans`
counts the re-preparations (Huly QB-114).

**Coroutine — prepare + execute**

```cpp
auto pr = co_await db.prepare("by_email",
    "SELECT id FROM users WHERE email = $1",
    qb::pg::type_oid_sequence{qb::pg::oid::text});
if (!pr.ok()) { /* … */ }
auto r = co_await db.execute("by_email", qb::pg::params{email});
```

**Callback — prepare + execute**

```cpp
db.prepare(
    "by_email",
    "SELECT id FROM users WHERE email = $1",
    qb::pg::type_oid_sequence{qb::pg::oid::text},
    [](qb::pg::transaction&, qb::pg::detail::PreparedQuery const&) {},
    [](qb::pg::error::db_error const&) {});
db.execute("by_email", qb::pg::params{email},
    [](qb::pg::transaction&, qb::pg::results rs) { (void)rs; },
    [](qb::pg::error::db_error const&) {});
```

**Alternate argument order:** **`execute(name, on_success, params)`** ([`transaction.h`](../src/qbm/pgsql/transaction.h)).

---

## Inline parameterized query (coroutine)

For a one-shot parameterized query, **`co_await db.query(sql, args...)`** binds the arguments and runs them in a single
call — no manual `prepare` name, no `type_oid_sequence`:

```cpp
auto r = co_await db.query("SELECT id, name FROM users WHERE id = $1", user_id);
if (r) for (auto [id, name] : r.result().all<int, std::string>()) { /* ... */ }

auto sum = co_await db.query("SELECT $1::int + $2::int", 2, 3);   // -> 5
```

Parameter OIDs are deduced from the C++ argument types. Internally it runs through the **unnamed** prepared statement (
`""`), so it does **not** pollute the prepared-statement cache and still gets **per-column result-format selection** —
binary for the OIDs on `common.h`'s whitelist, text for the rest — instead of the all-text columns a simple query
returns.
Cost is two server round-trips (Parse+Describe, then Bind+Execute) — the same as a manual `prepare`+`execute`, but one
call. Both phases stay in one queued command: another coroutine on the connection cannot replace the unnamed statement
between Parse and Bind. It returns **`qb::io::async::task<Reply<resultset>>`**, which owns the text and the values: they are
read by the call, so the task may be kept, returned from a function or spawned. The object it is called on has to live until
the task starts, as with every task of the connection: a spawned task starts at a later turn of the loop, and the
`Transaction &` a callback receives ends with its statement -- call `query` on the connection there. The overload requires at
least one bound argument, so `query(sql)` with no args still resolves to the simple-query awaiter above. For a hot, repeated query prefer a **named**
`prepare` (one round-trip after the first).

---

## Bulk data — `COPY` (coroutine)

`COPY` is PostgreSQL's high-throughput bulk path. Rows are never buffered in a result set in either direction, but only
**`copy_out`** (and **`query_stream`** below) is truly **constant-memory**. **`copy_in` is not** — it drains the whole
`source` into the output pipe before yielding (see the caveat under `copy_in`).

**`COPY … TO STDOUT`** → `db.copy_out(sql, sink)` delivers each `CopyData` chunk to `sink` as it arrives, in **constant
memory** regardless of export size:

```cpp
std::ofstream f("users.csv");
auto r = co_await db.copy_out("COPY users TO STDOUT (FORMAT csv)",
                              [&](std::string_view chunk){ f.write(chunk.data(), chunk.size()); });
```

**`COPY … FROM STDIN`** → `db.copy_in(sql, source)` pulls chunks from `source` (return `std::nullopt` to finish) and
sends each as `CopyData`, then `CopyDone`. A one-shot overload takes the whole payload:

```cpp
// streaming source (one row per call):
co_await db.copy_in("COPY t (id, v) FROM STDIN",
                    [&]() -> std::optional<std::string> { return next_line(); });
// or all at once:
co_await db.copy_in("COPY t FROM STDIN", std::string{"1\tx\n2\ty\n"});
```

The chunk bytes are the COPY wire format the statement selects (text/CSV: rows ending in `\n`; binary: the framed binary
stream — chunks need not align to rows). Both return `Reply<resultset>` (`ok()` on success, the row count in the
`COPY n` tag; the result set is empty). A failing COPY — bad table, or a `source` that throws — resolves the awaiter
with the **error** (the client sends `CopyFail`) and leaves the connection usable. A throwing `source` never corrupts
the protocol stream.

One connection admits one COPY operation at a time. If `copy_in` or `copy_out` is still
active, another COPY call returns a failed `Reply` without sending its SQL or invoking
its source or sink. Await the first reply before starting the next COPY on that connection.
Destroying the awaiting coroutine detaches its source or sink immediately, so its
captured variables cannot be used later. The connection stays reserved for that
COPY until the in-flight command finishes; a cancelled COPY IN sends `CopyFail`
if the server requests data after its source has been detached.
If the source destroys its own awaiting coroutine while being called, its returned
chunk is discarded and `CopyFail` ends the COPY without calling that source again.
The current COPY OUT sink and its owned captures stay alive until the invocation returns,
even if it destroys its own waiter or disconnects; detaching the sink prevents later invocations.
Ordinary chunk delivery borrows the operation and callable without copying either shared owner.
If cancellation detaches the sink or completion releases the operation during a call, ownership
is retained in that operation's outermost sink invocation until it returns. Nested calls share
that retention. This protects owned captures; it does not extend the lifetime of borrowed data.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:3385-3415,3423-3440,4850-4867,6116-6124 (CopyOperation / SinkInvocation / detach_sink; finish_copy; on_copy_data; copy_out) -->
The source or sink activates only when that command reaches the wire, so an earlier
plain SQL command cannot borrow it.

> **`copy_in` is _not_ constant-memory.** Unlike `copy_out`, it does **not** back-pressure on the socket: when the
`CopyInResponse` arrives it calls `source` in a tight loop and writes every returned chunk into the output pipe *
*synchronously**, only sending `CopyDone` once `source` returns `std::nullopt`. The entire input is therefore staged in
> the connection's write buffer before the awaiter yields. That buffer has a ceiling — exceed it and the connection is
> force-disconnected — so size your input (or your own external batching of separate `copy_in` calls) accordingly. A
`source` callback that lazily reads a row at a time bounds your *application* memory, but the bytes still pile up in the
> pipe; it does not make the transfer constant-memory. Only `copy_out` and `query_stream` stream in constant memory.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (copy_out, copy_in, on_copy_data, on_copy_in_response) -->

---

## Streaming a large result — `query_stream` (coroutine)

A plain `query()` buffers the **whole** result set. To process a result too large to fit in memory, *
*`db.query_stream(sql, batch_size, on_row)`** runs the query through a server-side `CURSOR` and invokes `on_row` for
each row, fetching `batch_size` rows per round trip — only one batch is ever held, so memory is constant regardless of
result size.

```cpp
std::uint64_t total = 0;
co_await db.query_stream("SELECT amount FROM ledger", 1000,
                         [&](auto row){ total += row[0].template as<long>(); });
```

Cursors need a transaction. If the connection is **idle**, `query_stream` opens its own (`BEGIN` … `COMMIT`, or
`ROLLBACK` on failure); if it is **already in a transaction** (`db.in_transaction()`), the cursor is declared there and
only closed — the caller's transaction is untouched. It returns `Reply<void>` (`ok()` once the whole result streamed,
else the server error), and the connection stays usable after a failure. If `on_row` throws, that stream stops, its
cursor is closed and the exception is **rethrown** from the `co_await`; what `on_row` returns is ignored -- returning
`false` does not stop a stream, throwing does. The `row` passed to `on_row` is a view valid only for that call — copy
out anything you keep.

**When the exception reaches you, the block may not have ended yet** (Huly QB-1284). Which comes first depends on who
else is in the block:

| The stream that throws is | Before the exception is rethrown | The block |
|:--|:--|:--|
| alone in the block `query_stream` opened | its cursor is closed, then the `ROLLBACK` is sent and answered | has ended |
| one of several overlapping streams in that block | its cursor is closed and the block is marked failed | is still open: the last stream to leave sends the `ROLLBACK` |
| in the caller's own transaction | its cursor is closed | is the caller's, untouched |

So a `catch` that starts new work assuming the rollback is done is right only for a stream that ran alone. With
overlapping streams, a statement queued in that `catch` runs inside that block and is rolled back with it: wait
for every overlapping stream to end -- each returns a failed `Reply<void>` or rethrows its own exception -- before
relying on the block having ended.

**Overlapping streams share the self-opened block.** Each stream names its own cursor (`qb_stream_cursor_<n>`, from a
per-connection counter), so two `query_stream` calls may be in flight on the same `database` at once. A PostgreSQL
session has only **one** transaction, so they do not each open one: the first stream issues the `BEGIN`, later ones only
**join** it, and the **last one to finish** ends it — `COMMIT` normally, `ROLLBACK` if *any* participant failed.
Should the block end otherwise before that end goes out, the last one out is told how, never `ok`: its session's end,
`connection is not established; query rejected (the handle is disconnected)` -- a COMMIT of it in flight then, that
its outcome is unknown (SQLSTATE 08007) --; another coroutine's ROLLBACK or failed end, that its end was not sent
(SQLSTATE 34000); another coroutine's COMMIT, `ok`. A stream that is not the last one out returns once its own work is
done: its `ok` says its rows were delivered -- its cursor closed, or gone with its session when its CLOSE was not
answered --, never that the block was committed: a COMMIT that fails is told to the last one out. When another stream
failed, the last one out sends the `ROLLBACK` and its `ok` still says its own rows alone: test every stream's reply. Every
statement the streams send for that block — each `DECLARE`, `FETCH` and `CLOSE`, the last one out's `COMMIT` or
`ROLLBACK`, and the `ROLLBACK` the connection sends when the last stream's frame is destroyed (its block open, or its
`BEGIN` not answered yet) — goes out at its turn only while the client still reads the block as the streams': no block
end counted since their `BEGIN`, and the connection's record of the block not ended. Another coroutine's string that
ends the block — `COMMIT AND CHAIN` or `ROLLBACK AND CHAIN`, `SELECT 1; COMMIT; BEGIN`, `SELECT 1; ROLLBACK; BEGIN`,
`SELECT 1; COMMIT AND CHAIN` — leaves the block it opened or chained to the code that sent it: nothing of the streams
reaches it. One such string is not seen: `ROLLBACK AND CHAIN` later in a string (its tag is `ROLLBACK TO SAVEPOINT`'s
too, and a block goes on) — the stream's next `FETCH` fails the chained block (`34000`), and the streams' `COMMIT` or
`ROLLBACK` ends it. A guest — a stream of a block it found open — has the count alone: `ROLLBACK` then `BEGIN` later in
a string is not seen for it either. The other way, `ROLLBACK TO SAVEPOINT s; BEGIN` in one string inside the streams'
block (the block goes on; PostgreSQL warns `25001`) reads as its end: nothing more of the streams is sent, and that
block is the sender's to end. A stream started while the last one out ends the streams' block waits for that end, then
opens a block of its own, or is the guest of a block the caller opened; what a stream started after an abandoned block
-- a unit's or the streams' -- meets is rule 3 of [One connection, one block](./transaction.md#one-connection-one-block).
Sharing one block also
means a *server* error in one stream aborts it for the others that overlap it. A caller-opened transaction is never
joined and never ended by `query_stream`.

**A cancelled stream.** What a destroyed stream leaves -- and who may enter a block the library manages -- is written
once, in [transaction.md](./transaction.md#one-connection-one-block).

> **A stream started while your own `begin()` is in flight is that block's guest.** Its `BEGIN` reaches its turn after
> yours was answered, finds your block open and is not sent: the stream declares, fetches and closes its cursor in your
> block, opens no block and ends none — your block is still open when the stream ended, and yours to end. Nothing to
> await first: a stream started before your `BEGIN` was answered and one started after it run the same.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6212-6420,6241-6282,6284-6287,6377-6412,5844-5852, qbm/pgsql/src/qbm/pgsql/commands.h:2156-2169,815-821,858-871, qbm/pgsql/src/qbm/pgsql/pgsql.h:5884-5890 (in that order: query_stream; the seat/guard bookkeeping; the cursor name; the last-one-out COMMIT/ROLLBACK; in_transaction; the abandoned block's ROLLBACK, rollback_abandoned_block; StreamStatement and its turn; watch_block_) -->

---

## `execute_file` / `prepare_file`

Both read the file then delegate to **`execute` / `prepare`**. A file is sent whole or not at all: one that is missing, a
directory, or whose reading fails part of the way is an error, and nothing reaches the server. The two paths report it
differently:

- **Callback overloads** ([`commands.h`](../src/qbm/pgsql/commands.h)) invoke **`on_error`** with an
  **`error::query_error`**, then **throw** it — wrap the call in `try`/`catch` if a missing or unreadable file
  must not propagate. Its text is the file's own after `Error reading SQL file: `.
- **Coroutine overloads** ([`commands.h`](../src/qbm/pgsql/commands.h)) report the
  file error as a failed **`Reply`** (check **`reply.ok()`**), its text as it is. The coroutine **`prepare_file`** yields
  **`Reply<PreparedQuery>`**, matching **`co_await prepare`**.

The system must report the path missing for the first message. Other lookup failures leave the decision to the open.
The file's own text is `SQL file not found: <path>`, `Cannot open SQL file: <path>` or, for a reading that stops before
the end, `Cannot read SQL file: <path>: <why>`. The path is written in UTF-8 on Windows, as its own octets elsewhere.

**Coroutine**

```cpp
auto r = co_await db.execute_file(std::filesystem::path{"schema.sql"});
auto pr = co_await db.prepare_file("mig", std::filesystem::path{"mig.sql"},
    qb::pg::type_oid_sequence{});
```

**Callback**

```cpp
db.execute_file(std::filesystem::path{"schema.sql"},
    [](qb::pg::transaction&, qb::pg::results rs) { (void)rs; },
    [](qb::pg::error::db_error const&) {});
db.prepare_file("mig", std::filesystem::path{"mig.sql"},
    qb::pg::type_oid_sequence{},
    [](qb::pg::transaction&, qb::pg::detail::PreparedQuery const&) {},
    [](qb::pg::error::db_error const&) {});
```

---

## NOTIFY (publisher)

The payload must contain fewer than 8,000 bytes. Both public forms accept 7,999 bytes and reject 8,000 bytes or more
locally before SQL is queued, with `client_error` (`code == "00000"`). Empty payloads still omit the payload clause.
A payload or a channel that holds a null byte is refused the same way, by its name and the byte's place: the statement is
one text of the protocol, which such a byte ends.
The callback form invokes its error callback and rethrows; the coroutine form returns a failed `Reply<void>`.
<!-- src: src/qbm/pgsql/pg_notify_sql.cpp:92-108; src/qbm/pgsql/error.cpp:145-156; src/qbm/pgsql/commands.h:1699-1717,2137-2139 -->

**Coroutine**

```cpp
auto r = co_await db.notify("chan", "payload");
(void)co_await db.notify("chan"); // omit payload in SQL
```

**Callback**

```cpp
db.notify("chan", "payload", qb::pg::discard_query, qb::pg::discard_error);
db.notify("chan", qb::pg::discard_query, qb::pg::discard_error);
```

---

## LISTEN / UNLISTEN

**Coroutine**

```cpp
(void)co_await db.listen("chan");
(void)co_await db.unlisten("chan");
(void)co_await db.unlisten_all();
```

**Callback**

```cpp
db.listen("chan", qb::pg::discard_query, qb::pg::discard_error);
db.unlisten("chan", qb::pg::discard_query, qb::pg::discard_error);
db.unlisten_all(qb::pg::discard_query, qb::pg::discard_error);
```

**Delivery:** register **`db.on_incoming_notify([](qb::pg::notification&& n) { … })`** on a plain **`tcp::database`** ([
`pgsql.h`](../src/qbm/pgsql/pgsql.h)). **`qb::pg::notification`** holds **`channel`**, **`payload`**, and the originating backend
PID **`server_backend_pid`**. The handler runs on the I/O thread when a `NotificationResponse` arrives.

**`notify_co_consumer`:** optional **`on_notify`**, **`on_notify_dropped`**, **`co_await receive()`** — a stream that
marks every hole (a reconnection, an overflow) with a gap marker.
**`notify_cb_consumer`** is the callback-only twin: **`on_notify`** and **`on_gap`**, no queue, so it never drops a
notification (until 3.3 it was an alias of `notify_co_consumer`, whose unread queue filled and dropped every later
NOTIFY — Huly QB-1092) ([`pgsql.h`](../src/qbm/pgsql/pgsql.h)). See
[`tests/integration/notify/listen-notify.cpp`](../tests/integration/notify/listen-notify.cpp) for the `pump_until` and ordering patterns.

---

## `constexpr` discards

```cpp
using namespace qb::pg;
db.execute("VACUUM ANALYZE", discard_query, discard_error);
db.prepare("n", "SELECT 1", {}, discard_prepare, discard_error);
```

Defined in **`pgsql.h`**.

---

## Quick matrix

| Goal              | Coroutine                                           | Callback                                  |
|:------------------|:----------------------------------------------------|:------------------------------------------|
| Simple SQL        | **`co_await execute` / `query`**                    | **`execute(..., cb, err)`**               |
| Prepare           | **`co_await prepare`**                              | **`prepare(..., cb, err)`**               |
| Prepared exec     | **`co_await execute(name, params)`**                | **`execute(name, params, cb, err)`**      |
| File              | **`co_await execute_file` / `prepare_file`**        | **`execute_file` / `prepare_file`** + cbs |
| NOTIFY            | **`co_await notify`**                               | **`notify`** + cbs                        |
| LISTEN / UNLISTEN | **`co_await listen` / `unlisten` / `unlisten_all`** | same + cbs                                |

---

## Inside an actor versus standalone

| Context                | Coroutine form                                                        | Callback form                                       |
|:-----------------------|:-----------------------------------------------------------------------|:-----------------------------------------------------|
| **Actor**              | `co_await` inside `onInit()`, or inside an `Actor::spawn` body        | enqueue and return — the core's loop pass drives it |
| **`main` / test / CLI** | `qb::io::async::run_sync(awaiter)`                                   | enqueue, then `run()` / `run_once()` / `await()`    |

Inside an actor, `run_sync`, `run_once` and `await()` are all the same defect wearing three names: each stops the
`VirtualCore` until it returns, and none of them says so. `Actor::spawn` is the form that lets the handler return.
[actors.md](./actors.md) is the page for that — the connection's lifetime, what `kill()` does to a parked `co_await`,
and how to bound one.

---

## Related

- [actors.md](./actors.md) — running these operations from inside a `qb::Actor`
- [transaction.md](./transaction.md) — **`begin`**, **`then`** / **`error`**, **`await()`**
- [results.md](./results.md) — **`results`**, **`Reply`**
- [types.md](./types.md) — **`params`**, OIDs, `timestamptz` ↔ **`qb::wall_time`**
- [error_handling.md](./error_handling.md) — **`error::db_error`**, the **`Error`** command
