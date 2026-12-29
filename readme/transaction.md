# Transactions and command queues

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

How `qb::pg::detail::Transaction` drives `BEGIN`/`COMMIT`/`ROLLBACK`, savepoints, isolation modes, statement timeout,
and `LISTEN`/`NOTIFY` — through both the fluent callback API and the `co_await` coroutine API.

**Prerequisites:** [connection.md](./connection.md) (you need a connected `database`) — **See also:
** [actors.md](./actors.md), [queries.md](./queries.md), [results.md](./results.md), [error_handling.md](./error_handling.md), [types.md](./types.md)

---

## Summary

A `qb::pg::tcp::database` (and `qb::pg::tcp::ssl::database` on an OpenSSL build) **is** the root
`qb::pg::detail::Transaction`. The same object owns the socket, the wire-protocol state, the prepared-statement storage,
and two FIFO queues that every operation extends. `begin`, `execute`, `savepoint`, `listen`, and `notify` each enqueue
work; the work runs later when the qb-io event loop turns.

Two API styles sit on top of those queues:

- **Callback (fluent):** `db.begin(on_success, on_error, mode)` and friends return `Transaction&` immediately so calls
  chain. Completion fires the callbacks when the loop runs. Inside a `begin` success callback you receive a
  `qb::pg::transaction&` (the alias for `detail::Transaction`) on which you enqueue the body of the block.
- **Coroutine (`co_await`):** `db.begin()`, `db.execute(sql)`, `db.commit()`, and friends return an awaiter; `co_await`
  -ing it yields a `qb::pg::Reply<T>`. Check `r.ok()` (or `if (r)`) before reading `r.result()`.

The public include is `#include <qbm/pgsql/pgsql.h>`; the public namespace is `qb::pg` (`qb::pg::detail` for the
`Transaction` base itself). The aliases you use day to day are `qb::pg::transaction` (the callback parameter type),
`qb::pg::params` (prepared-statement arguments), and `qb::pg::Reply<T>` (coroutine results).

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> InTransaction: begin(mode)
    InTransaction --> InTransaction: execute · savepoint
    InTransaction --> Committed: commit
    InTransaction --> RolledBack: rollback · or error → transaction_abort
    Committed --> [*]
    RolledBack --> [*]
```

---

## Concepts

### One object, two queues

<!-- src: src/qbm/pgsql/transaction.h:176-181, src/qbm/pgsql/transaction.cpp:323-359,415-438 -->

`Transaction` holds:

- `_sub_commands` — a queue of nested `Transaction` command objects (`Begin`, `End`, `SavePoint`, `EndSavePoint`,
  `Then`, `Error`, `Prepare`, …) processed in FIFO order. These own your callbacks and the block lifecycle.
- `_queries` — a queue of `ISqlQuery` instances (`BeginQuery`, `CommitQuery`, `RollbackQuery`, `SavePointQuery`,
  `SimpleQuery`, …) that are the wire-level units actually sent to PostgreSQL.

```mermaid
flowchart TB
    T["qb::pg::detail::Transaction<br/>(the database object itself)"]
    T --> SC["_sub_commands — FIFO of lifecycle commands<br/>Begin · End · SavePoint · Then · Error · Prepare …"]
    T --> Q["_queries — FIFO of wire units (ISqlQuery)<br/>BeginQuery · CommitQuery · SimpleQuery …"]
    SC -- "each command pushes 1+ queries" --> Q
    Q -- "sent when the event loop turns" --> PG["PostgreSQL"]
```

A command (lifecycle unit) pushes one or more queries (wire units). `Transaction` is **non-copyable and non-movable** —
the default, copy, and move constructors and assignment operators are all deleted (`src/qbm/pgsql/transaction.h:440-448`). Hold it
by reference or pointer; never by value.

### The loop drives completion

Nothing in the callback path blocks. Each `execute(..., cb, err)` returns `Transaction&` the instant it has enqueued the
command. The command completes when something turns the qb-io event loop — your actor's `VirtualCore`, a standalone
`qb::io::async::listener`, or an explicit drain (see `await` below). If your application already runs the loop (the
normal case inside an actor), you do **not** call `await` after every statement.

### Status and `await`

<!-- src: src/qbm/pgsql/transaction.cpp:544-681, src/qbm/pgsql/transaction.h:1311-1367 -->

`Transaction::await()` is a **blocking drain on the current thread**: it pumps
`qb::io::async::listener::current.run(EVRUN_ONCE)` until both queues are empty, then returns a `status` snapshot. It is
the synchronous bridge for tests and scripts, not the path you use inside a running actor.

`status` reports success only when the batch drained with no failed sub-result **and** no PostgreSQL/client error was
recorded (the success sentinel is `_error.sqlstate == sqlstate::unknown_code`):

```cpp
auto st = db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await();
if (st) {                       // explicit operator bool
    auto rows = st.results();   // qb::pg::results
} else {
    auto const& e = st.error(); // qb::pg::error::db_error
}
```

**Read the failure on the `status` that `await()` returns, and keep that status in a variable** (Huly QB-1284). Two
shapes look equivalent and are not:

```cpp
db.await();
inspect(db.error());                  // WRONG: misses a failed statement
auto const& e = db.await().error();   // WRONG: a reference into a temporary

auto st = db.await();                 // right
if (!st)
    inspect(st.error());
```

Made outside the connection's callbacks, on a ready connection whose session goes on, `await()` resets the connection's
`error()` and result to neutral as it returns -- the failure of its window is in the `status`, and nowhere else. `status::error()` returns a reference into
the status, which is returned by value: bound through `db.await().error()`, it dangles at the end of the statement.
And an `await()` made where it could never return -- under a completion callback of the connection or a handler of its
read dispatch, with work queued -- is refused at once: a failed status whose error says why, nothing cancelled. The
work still runs: do not submit it again.

`await()` is careful about work that completed *synchronously* before it was called: a failure recorded as the program
queued its statement (for example client-side validation of a prepared statement, a refused COMMIT) is restored into the
snapshot instead of reporting a false success -- whatever that statement's callback queued after it. `qb::pg::await(db)` is a free-function forwarder to
`db.await()`.

An `await()` -- on the connection or through a block -- reports in its `status` the failures of its own window (Huly
QB-1283): the first failure written on the awaiting node while it waits -- a statement's ERROR (recorded before its
callback runs, on the statement and on every node it fails, up to the connection or to the first savepoint, which may
recover it; a node below the connection keeps it in its `error()`), the error of a callback that threw, a session's end
(the loss, a FATAL, the client's end, recorded as the connection says it, before any callback of the user runs, in every
`await()` open on the connection, a block's too), a refusal -- is recorded at that moment, the cause (3.3.0 reported the
last one written), and nothing written later in the same loop turn (a callback's refused push, a new attempt's install,
the next session's start, a nested `await()`) replaces it or turns it into a success; with nothing recorded, a failure found at entry that no `await()` reported yet -- nothing queued then, or written by the program's own call the `await()` is chained on --, its text the connection's word at that time --
or, when that word holds no cause (a throw leaves the connection none), the first cause that reached the connection
since its result was last made true, which that `await()` reports once and every later failure replaces -- the root's
kept cause lives exactly as long as the false result it explains: it is cleared where the root's result is made true,
and nowhere else (`prepare_reconnect()` makes it true: a new attempt owes nothing of the old session, whose statements
were each told their outcome; so does a session's `ready`; a reconnection run's new link resets `error()` and keeps the
result, and the cause with it: the loss it follows is still owed to an `await()`, in its own words) (a failure found at entry and written in the loop -- an earlier statement's ERROR, a session's end -- with work queued
at entry is that work's await()'s to leave: the await() reports its own work, never an earlier operation's, and resets
`error()` at its exit, as 3.3.0 did -- the statement it failed reports it when it goes: an `await()` opened between a
statement's ERROR and its ReadyForQuery reports that ERROR; one written by the program's own call outside the loop's
run -- a statement refused at its turn inside `execute()`, before anything of it left -- is reported by the `await()` chained on that call whatever is queued at entry: 3.3.0 reported success
when that statement's callback had queued more work; another call of the program before that `await()`
(`execute(a).execute(b).await()` is two calls), a turn of the loop, or another run of the program's code on a core (the
next event handler or tick callback, whichever actor's) makes it an earlier operation's, and one written
while the loop runs -- by a coroutine, a timer, a deferred call, a callback -- is told to its own caller only, as 3.3.0
did); else success -- never a
success for a failure recorded on the awaiting node (a statement a savepoint recovered is none). The record is per node:
an `await()` reports its node's outcome, and never changes the state of a node below the connection's root -- a block's
result is its accumulated outcome, which its COMMIT or ROLLBACK, its fluent `.then()` / `.error()` and the queue read: a
block that failed (its callback threw, a statement failed, a `.then()` chained in it threw) is rolled back, awaited or
not. What it waits on may be destroyed while it waits -- the connection by a hook allowed to destroy it, a block's node
by its own completion when the block is awaited outside its callbacks --: it then returns at once and reads nothing of
it again, false with `the connection was destroyed while this await() waited`, or the block's outcome: the first failure
of its subtree -- the failing statement's error, however deep, recorded on every node it fails --, else success: its
statements' outcome, not its COMMIT's, which an `await()` on the connection reports (a ROLLBACK with the block's cause);
and no rows (they are its callbacks'). Such a block's `await()` returns when the block's node completes, its COMMIT or
ROLLBACK still queued; an `await()` on the connection waits for those too (`db.begin(...).then()`). The block reference
-- the `Transaction &` its callback is handed -- is valid until the block completes: using or awaiting it after is a
dangling reference -- a block or a savepoint that has failed (a statement of it, a callback of it that threw, a
`.then()` chained in it that threw) stays valid until its ROLLBACK / ROLLBACK TO is answered. Every statement has ONE
outcome: a block, a savepoint or a statement's callback whose result has gone false -- its callback threw, a statement
it queued failed, a `.then()` chained on it threw: one rule for one event -- sends nothing more it queued, and each
statement queued on it -- one its callback queued before it threw, one a failing statement's error callback queued, one
queued after a failing one -- is told, a client error naming the block's failure (`not sent: the block it was queued in
had failed -- ...`); a statement queued under a statement's callback after one that failed is told the same (`not sent:
the statement it was queued under had failed -- ...`); a coroutine awaiting one is resumed with it. Each is a completed
query: `on_query_complete` is told and `stats()` counts it. What is queued on a failed block while it is kept is told
when its ROLLBACK is answered, a second text (`not sent: the block it was queued in has ended, rolled back -- ...`; on a
kept SAVEPOINT, whose ROLLBACK TO the block goes on after, `not sent: the savepoint it was queued in was rolled back --
...`):
after it the handle is gone. A statement that must run after a failure is queued on the CONNECTION (`db.execute(...)`
from the error callback), never on the failed block's or the failed statement's handle; it runs after the block's
ROLLBACK. A callback told "not sent" that queues again on the same failed handle is told again at once, for as long as
it does (the module logs one warning past 1000 times). A database destroyed while a failed block is kept runs none of
its callbacks, nor resumes a coroutine awaiting a statement queued on it. A session that ends while a failed block's
ROLLBACK is in flight tells what was queued on that block the connection's word, as every other statement of that drain.

What the error callback passed to `begin` or `savepoint` hears when the session ends (Huly QB-1284)

| When the session ends | Block owner | Savepoint owner | Body statements |
| --- | --- | --- | --- |
| The client disconnects between statements, in the first success callback | No call | No call | The next statement gets `database disconnected by client` |
| The peer drops the link with a body statement in flight | No call | No call | That statement and the next get `database disconnected` |
| COMMIT or RELEASE is in flight | SQLSTATE `08007`, COMMIT outcome unknown | `database disconnected` | Already answered |
| ROLLBACK or ROLLBACK TO is in flight | `database disconnected` | `database disconnected` | The failed statement keeps its server error |

The closing node waits behind the body from the start. Only when it holds a closing query does the loss reach its
callback. If the client cannot build that query, it calls the owner once with the allocation failure and ends the link.

A savepoint's `await()` likewise reports its own outcome: rolled back to -- its callback threw, a statement in it failed
--, it reports why, and a fluent `.error()` chained in it runs and a `.then()` does not, though the enclosing block goes
on and may commit; its error callback that throws is contained: the enclosing block is rolled back, the throw its cause,
and the link goes on. A COMMIT, END or PREPARE TRANSACTION that PostgreSQL answers with ROLLBACK -- the transaction had
failed -- is a FAILURE, SQLSTATE 25P02: the statement the query begins with, read past blanks, empty statements and
comments (`co_await db.commit()`, `execute("COMMIT")` or `END`, a prepared COMMIT or END executed by name -- its SQL
read from the statement cache --, a block's own COMMIT, a query stream's shared block); a string of several statements
reports that first statement's answer -- what follows it in the string ran after it, a later ROLLBACK, ROLLBACK TO or
ABORT included. An inline `query("COMMIT", args...)` commits a good transaction; in a failed one PostgreSQL refuses it
at Bind with its own 25P02, which does NOT end the transaction: the block is still open and failed. The transaction
status is known at the answer for a statement that RAN and is its string's first: BEGIN and START TRANSACTION start the
block, the statement that ends it ends it (`in_transaction()`), and an ERROR inside a block fails it
(`in_failed_transaction()`). An ERROR that answers a statement which would end the block (COMMIT, END, ROLLBACK, ABORT,
PREPARE TRANSACTION) is not guessed: one that ran ended the block, rolled back (a deferred constraint at COMMIT:
`E:23503 | Z:I`), one that did not run left it open and failed (a syntax error in the COMMIT text: `E:42601 | Z:E`,
PostgreSQL 18.7) -- the status stays as it was until the ReadyForQuery says which, and `last_transaction_failed()` is
set there when the block ended; a later statement of a string is read at the ReadyForQuery too (an `INSERT ...; COMMIT`
whose COMMIT fails reads failed and open until `Z:I`). `with_transaction` -- and a `query_stream`'s own block -- acts on
ITS block, on the server's word. Who is refused at the entry, and with which words, is rule 4 of "One connection, one
block" below; a unit refused sends nothing. Its BEGIN arms a record of the block it opens (a BEGIN that finds a block
open all the same is refused, and the body never runs); every decision after it is taken once each statement queued
before has had its ReadyForQuery, on that record -- never on `in_transaction()` when the coroutine
happens to run: a COMMIT that ran and failed leaves the session idle, and another unit of work may have begun a block of
its own by then. When the body returns: the block open and sound, COMMIT; open and failed, ROLLBACK and 25P02; ended by
the body with a COMMIT, a ROLLBACK or a PREPARE TRANSACTION the server accepted, nothing is sent for it and the body's
value is the success -- "success" means the body returned and its block did not end against it --; ended against the
statement meant to end it (an ERROR, a COMMIT answered ROLLBACK), the failure with the server's error; ended by the end
of the session, the failure -- and when its end (a COMMIT, a PREPARE TRANSACTION) had left the client and its answer
was lost with the session, the failure that says its outcome is unknown: SQLSTATE 08007, "the transaction may have been
committed". A block that plain SQL opened on the unit's own session after the body ended its own
(`COMMIT; BEGIN; ...`) is ended by what the unit answers: COMMIT when it answers success -- that COMMIT's failure is
then the unit's --, ROLLBACK when it answers a failure, an exception included; a COMMIT the body sent itself stands; on
a session it did not begin in the unit's end sends nothing -- such a block, lost with the unit's session, was never
committed: the unit answers `connection is not established; query rejected (the handle is disconnected)`, as 3.3.0
did, or that an outcome is unknown (08007): that block's COMMIT in flight when the session ended, or the unit's own block
committed by a string that failed at a later statement; the unit reads it from what its own session left, whatever later
sessions, its body or other coroutines do before it resumes, the connection's *destruction* included --, while a statement its body sends after the loss goes on the
connection's next session like any statement of the connection -- outside the unit, committed alone or inside whatever
block is open there, a block it opens left open --, the unit's own failure the loss, unless its body throws: a
`transaction_abort` gives its own error -- the connection destroyed, the refusal above in its place --, any other
exception goes on to the caller; a block a stream or another unit opened is its owner's, never ended by a unit. Its own COMMIT failed: the status of that COMMIT's ReadyForQuery decides -- `E`, the
block left open and failed, ROLLBACK; `I`, the server ended the block, nothing is sent. Its waits are the connection's,
ended as every statement's wait is: by the answer, by the link's loss, or by the caller's own deadline
(`with_deadline()`), which destroys the wrapper -- never by the connection's destruction, which resumes no coroutine
that waits on the server ([Destruction](./connection.md#destruction-and-a-database-kept-in-static-storage)). A wrapper
whose frame is destroyed leaves its block to the rule of an abandoned block (rule 3 of "One connection, one block").
A server that holds a
ReadyForQuery holds the wrapper as it holds any statement; once the answer comes, the connection ends the block by that
rule and the next `with_transaction` runs (Huly QB-1283). On the connection it then leaves `error()` and the result:
made from the connection's own drain, or from one of its hooks or callbacks while it is not `ready` (a session that
ended, or one not begun yet), as it found them; if a session -- a live link, from AuthenticationOk, lost or ended by the
client -- ended while it waited, `error()` is the connection's word at return (the loss, the FATAL, the client's end --
or, once a new attempt's link is installed, that attempt's: nothing yet, `unknown error`); if a session began while it
waited, `error()` as the connection left it, neutral at `ready`; made while the connection is not `ready`, `error()` and
the word kept beside it as found -- the connection's last word, which `disconnect()` and every "once down" reading read;
otherwise both reset, as 3.3.0 did. Outside the first case the result is reset: a failure is reported once -- the
`status`, what failed in its window or was found unreported with nothing queued; `error()`, the connection's last word;
a word put back (`disconnect()` between two attempts) keeps its reported mark. Under a completion callback of the
connection, or a handler of its read dispatch (`on_notify`, `on_notice`), where nothing of the connection is sent or
read until the handler returns, an `await()` that finds work queued could never return: it is refused at once, its
`status` saying why, and cancels nothing -- the work stays queued and runs (under a read-dispatch handler it was already
sent): do not submit it again. On the connection during a handshake, an `await()` waits for the handshake's own
statements (the LISTEN replay, the hook's) and reports them. A session begins at `ready`, with the result true and
`error()` neutral, whatever its handshake failed; the link's install sets no result, as in 3.3.0, so an `await()` with
nothing queued made during a later handshake reports the earlier drain's failure if no `await()` reported it.

### One connection, one block

1. **One connection is one session with one block.** While a block is open, *every* statement the connection runs is in
   it and shares its end, whoever queued it -- another coroutine's, the next statement of a coroutine whose stream or unit
   was cancelled. A write that must not share a stream's or a unit's end goes on another connection.
2. **Two kinds of block are managed by the library:** a unit's (`with_transaction`), and the streams' (`query_stream`:
   the first stream opens it, later ones join, the last one out ends it). A block opened by `begin()` or a hand-written
   `BEGIN` is the caller's, and the caller ends it -- unless a unit ends first on the same connection: a unit ends the
   block open at the moment it ends (rule 4).
3. **Abandoned.** The frame that owned a managed block is destroyed (a deadline, a lost `when_any`) -- a unit's frame,
   or the *last* stream of the streams' block. Its `BEGIN`, not at its turn yet, is never sent, and stops counting at
   once: a unit begun next is not refused for it. Its `BEGIN` in flight, or its block open: that block's `ROLLBACK` takes
   its place in the connection's queue at the destruction. A unit's is sent at its turn while the unit's record lives:
   the block it names then, chained or not -- a `COMMIT AND CHAIN` or `ROLLBACK AND CHAIN`, the body's own or a string
   another coroutine queued inside the block before the destruction, leads the record, and the `ROLLBACK` ends the
   block it led to; that coroutine's later statements, queued behind the `ROLLBACK`, run outside any block. The streams'
   is sent while the count of block ends taken at their `BEGIN`'s turn holds: the streams never chain, a chain in their
   block is another coroutine's, and the chained block is left to it -- except a `ROLLBACK AND CHAIN` later in another
   coroutine's string, which the client does not see (below, "A connection has one transaction"): the count holds, the
   record names the chained block, and the streams' `ROLLBACK` ends it. The rule
   is the queue's ORDER: what the queue places ahead of that `ROLLBACK` runs in the block and is undone with it -- what was
   queued before the destruction, and what a callback of a statement queued before queues later, since a callback's
   statements run under their statement --; what is queued behind it runs outside -- the same coroutine's next write
   included. A `BEGIN` that went without opening a block (answered with an error -- from that error on, its
   ReadyForQuery read with it or later --, refused at its turn, failed by the session's end), or a block the session's
   end already ended, leaves nothing to end: nothing is queued for it. A frame touches nothing of a connection that was
   destroyed -- a unit's or a stream's, destroyed after it or resumed after it (its session ended, the connection
   destroyed before the frame's turn): resumed, it is told `connection is not established; query rejected (the handle is
   disconnected)` wherever it waited -- the gate, its `BEGIN` (sent, or dropped at its turn), a `FETCH`, its body (its
   `transaction_abort` too), its `COMMIT` or `ROLLBACK` --, never the words the session's end failed its statement with
   (`database disconnected by client`). A frame that still waited on the server at the destruction, its session live,
   is not resumed at all ([Destruction](./connection.md#destruction-and-a-database-kept-in-static-storage)). A stream
   destroyed while another stream still shares the block abandons nothing: the block lives on with its sharer, and rule 1
   holds for whatever anyone queues -- the destroyed stream's own coroutine included.
   While that `ROLLBACK` is to come, whoever owned the block: a stream begun waits for its answer, then opens its own
   block or is the guest of a block the caller opened since (the session ending meanwhile, the waiting stream is told
   `connection is not established; query rejected (the handle is disconnected)`, as a statement queued after that end
   is); a unit begun is refused while that block is open or its `BEGIN` in flight (rule 4). Limits: a `ROLLBACK` the
   server refuses leaves the block open and failed until the session ends or the program sends its own `ROLLBACK` --
   the waiting streams go all the same and are its guests (`25P02`); with no memory for that `ROLLBACK`, the
   connection ends in its place, and the server ends the block with it; a block the unit's body opened by plain SQL after ending its own (`COMMIT; BEGIN`) is no
   record's -- the unit left it, and a frame destroyed then leaves it open until the program or the session ends it.
4. **Entered.** Nothing enters a managed block by a `BEGIN` of its own when the client knows the block: a unit begun
   while a unit's or the streams' `BEGIN` is queued, or a block is open, is refused -- "a transaction block is open, being
   begun or being rolled back on this connection; units do not nest (a SAVEPOINT inside a unit); after a deadline, retry
   once the abandoned block has ended -- with the session, should the server refuse its ROLLBACK" --; a stream there is that block's guest. A `begin()` is not refused: called while
   a managed block's `BEGIN` is queued or in flight, or its block is open -- the streams', or a unit's (another
   coroutine's, or the unit's own body) --, it is sent, PostgreSQL answers it inside that block (`25001`: nothing opens),
   and the caller is told ok; that block's end -- the last one out's `COMMIT`, the unit's `COMMIT` or `ROLLBACK`, an
   abandoned block's `ROLLBACK` -- then ends what the caller takes for its block: its next write runs outside any block
   and stays, and its `rollback()` is told ok and undoes nothing. A block the caller opened itself -- `begin()` on a
   connection in no block, or a hand-written `BEGIN` -- is the caller's: a unit begun there is refused, a stream there is
   its guest, and neither the streams' end nor an abandoned block's `ROLLBACK` ends it. A unit does: a unit ends the
   block open at the moment it ends. A unit running while the caller opens its block -- its body ended the unit's own
   block first (its own `COMMIT`), or the unit's block ended under it -- finds that block open when its body returns,
   and ends it as it ends one plain SQL left open on its session: `COMMIT` when it answers success, `ROLLBACK` when it
   answers a failure; the caller's next write then runs outside any block and its `rollback()` is told ok and undoes
   nothing. Two coroutines must not interleave blocks on one connection: call `begin()` on a connection no stream and
   no unit is using, or use `with_transaction`. A `begin()` inside a block a raw `begin()` or a hand-written string
   opened: the server's warning, nothing more.

### `Reply<T>` (coroutine results)

<!-- src: src/qbm/pgsql/pg_reply.h:30-126,224-228,267-286 -->

Coroutine overloads return `pg_reply_awaiter<T>`; awaiting one yields `qb::pg::Reply<T>`:

- `r.ok()` / `if (r)` — success flag.
- `r.result()` — the value (`resultset` for queries, `PreparedQuery` for `prepare`); `Reply<void>` carries no value (
  used by `notify`, `listen`, and `with_transaction` over `task<void>` bodies).
- `r.error()` — `qb::pg::error::db_error` on failure. A named success shares the error with text
  `unknown error`. A temporary gives you its error by value, even when the reply is const.

Coroutine results are delivered through `resultset::deep_snapshot()`, so a `Reply<resultset>` owns a deep copy that
stays valid after the transaction's transient buffers are reused.

> **Awaiter vs `task`.** The single-op entry points (`execute`, `query(sql)`, `prepare`, `begin`/`commit`/`rollback`,
> savepoints, `notify`/`listen`) return `pg_reply_awaiter<T>`. `copy_out`, `copy_in`, `query_stream`, and the inline
> `query(sql, args...)` return `qb::io::async::task<Reply<T>>` instead. The inline query awaits one queued operation
> that owns both Parse and Bind; the other helpers may chain operations. Both forms are `co_await`-only and yield
> the same `Reply<T>`, so this distinction does not change how you call them.

---

## The callback transaction block: `begin` / `End`

<!-- src: src/qbm/pgsql/commands.h:1286-1312, src/qbm/pgsql/commands.h:66-236 -->

`begin` does **not** take a `commit` callback. It pushes a `Begin` command, which itself queues an `End` command:

1. `begin(on_success, on_error, mode)` pushes `Begin` (carrying `on_success` and the `mode`) plus a paired `End` (
   carrying `on_error`). The two are queued as one: a `begin()` or a `savepoint()` that throws (`std::bad_alloc`) leaves
   the queue as it was, and nothing of its block.
2. `Begin`'s constructor queues a `BeginQuery` that emits `BEGIN <mode>` (plus an optional
   `SET LOCAL statement_timeout`, see below).
3. When `BeginQuery` succeeds, the framework calls `on_success(*this)`, where `*this` is the `Begin` command exposed as
   `qb::pg::transaction&`. Your lambda enqueues the block body (`tr.execute`, `tr.savepoint`, …) onto **that** inner
   context.
4. When `Begin` is popped from its parent queue, `Begin::on_before_pop` copies the running result into `End` and calls
   `End::on_end_transaction`, which queues a `CommitQuery` on success or a `RollbackQuery` on failure.

So **COMMIT/ROLLBACK in callback style is the `End` command**, chosen automatically from the block's accumulated
result — there is no `commit(cb, err)`. Explicit `co_await db.commit()` / `db.rollback()` exist only on the coroutine
path.

**Error routing.** A failed `BeginQuery` routes to the `on_error` you passed to `begin`; commit/rollback failures route
to the same `End` error callback. If your `on_success` body **throws**, `Begin` catches it, marks the block failed, and
forwards a `qb::pg::error::client_error` carrying `what()` to `End`'s error callback (`src/qbm/pgsql/commands.h:189-202`).

```cpp
#include <qbm/pgsql/pgsql.h>

void run(qb::pg::tcp::database& db) {
    db.begin(
        [](qb::pg::transaction& tr) {
            tr.execute("INSERT INTO accounts(id, balance) VALUES (1, 100)",
                       qb::pg::discard_query, qb::pg::discard_error);
            tr.execute("UPDATE accounts SET balance = balance - 10 WHERE id = 1",
                       qb::pg::discard_query, qb::pg::discard_error);
        },
        [](qb::pg::error::db_error const& err) {
            // BEGIN failed, or COMMIT/ROLLBACK reported an error
            (void) err;
        },
        qb::pg::transaction_mode{}); // default mode → plain BEGIN
}
```

A two-argument `begin(on_success, mode)` overload exists; it installs an empty error callback.

The same rule applies to `begin`, `savepoint`, `then`, `success` and `error`.

The statement owns its callback until it has been called: a temporary is moved in, one given by name is copied, and
`std::ref(callback)` shares yours, to be kept alive until it has been called. A name whose copy may not be the same
callable does not compile, and the message says what to write. `std::move(callback)` or `std::ref(callback)` for a
type that does not copy, a `std::function`, a `mutable` lambda with a capture or an object whose call operator is not
const; `std::ref(callback)` for a polymorphic class that is not `final`, a CRTP base or a class that shares itself.

A const name is called as const. A function given by name stays a function reference. If the copy throws, the call
propagates the exception and queues nothing. As in 3.3.0, moving a base reference into a statement takes only the
base.
<!-- src: src/qbm/pgsql/commands.h:48-55,1242-1253 -->

### `then` / `success` / `error` chaining

<!-- src: src/qbm/pgsql/transaction.h:1260-1288, src/qbm/pgsql/commands.h:693-725,899-942 -->

- `then(cb)` and `success(cb)` (aliases) push a `Then` command. When it is popped, if the parent's result is still
  success, `cb(*parent())` runs with the same `Transaction&` you chained from.
- `error(cb)` pushes an `Error` command. When popped, if the parent's result is failure, `cb` runs with a copy of
  `parent()->error()`, lent as a `const` lvalue.
- An exception from `then(cb)` becomes a client error on that chain. A following `error(cb)` sees it, and `await()`
  reports failure even when the chain is attached directly to `database`. SQL completed before the callback is not
  undone merely because the callback threw.
<!-- src: src/qbm/pgsql/commands.h:713-724, src/qbm/pgsql/transaction.cpp:146-156 -->

These lambdas execute **when the command is popped during queue draining**, in FIFO order relative to the other
sub-commands — not inline after the C++ statement. Where you chain matters:

| Call site                            | `parent()` for `then`/`error` | Meaning                                                                                                                                                                                 |
|:-------------------------------------|:------------------------------|:----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `db.begin(...).then(f).error(g)`     | the root `database`           | `Then`/`Error` are enqueued *after* the `Begin`/`End` pair, so they run after the whole block has committed or rolled back. Use for follow-up work that depends on the block finishing. |
| `tr.then(f)` inside the `begin` body | the `Begin` sub-transaction   | Chains within the block's own subtree — use for intra-block sequencing before `End` runs.                                                                                               |

There is no separate "next" type: `then` passes `*parent()`, the parent transaction reference. Chained on the
connection itself, the parent is the connection: once a statement of the session failed, every later top-level
`.then()` is skipped and its `.error()` runs until an `await()` resets the connection's result -- as in 3.3.0 --, and a
new session (a reconnection, a `connect()` made again) starts with it true when it becomes `ready` -- a handshake's
failed statement is the handshake's (Huly QB-1283).

---

## The coroutine transaction block

<!-- src: src/qbm/pgsql/commands.h:2006-2084, tests/integration/api/coro-api.cpp:252-276 -->

The coroutine path is imperative: `begin` / `execute` / `commit` (or `rollback`) are explicit, and you branch on `ok()`.

```cpp
#include <qbm/pgsql/pgsql.h>
#include <qb/io/async.h>

qb::io::async::task<void> transfer(qb::pg::tcp::database& db) {
    auto b = co_await db.begin();
    if (!b.ok())
        co_return;

    auto upd = co_await db.execute(
        "UPDATE accounts SET balance = balance - 10 WHERE id = 1");
    if (!upd.ok()) {
        (void) co_await db.rollback();
        co_return;
    }

    auto c = co_await db.commit();
    if (!c.ok())
        (void) co_await db.rollback();
}
```

`commit()` and `rollback()` are coroutine-only (`co_await` → `Reply<resultset>`); there are no callback twins. Use the
`End` command (the callback `begin` path) when you want implicit commit/rollback in callback style.

A block whose session ended -- the link lost, or `disconnect()` then `connect()` -- holds nothing on the next session.
The connection keeps a record of it and refuses, never sends, the first string that would end a block before it opens
one -- any `COMMIT`, `COMMIT AND CHAIN`, `END` or `PREPARE TRANSACTION` among its statements --, on whatever session or
server comes next, once. The refusal says what is known of that block:

- its end never left the client -- the session ended before its `commit()` --: `transaction block lost with its session;
  query rejected (nothing done in that block, the last one of the session, was committed)`, a `connection_error`; a
  `rollback()` goes out and is told ok;
- its `COMMIT` or `PREPARE TRANSACTION` left the client and its answer was lost with the session: its outcome is unknown --
  the transaction may have been committed, a prepared transaction may exist on the server --, SQLSTATE 08007
  (`sqlstate::transaction_resolution_unknown`). The string that held it was told the same, or the server's FATAL where that
  answered it. A `rollback()` is refused as well: it would be told ok for a block it ends nothing of. The client does not
  guess: a program that must know reads its data, or ends the transaction it prepared with `COMMIT PREPARED` / `ROLLBACK
  PREPARED`;
- whether a block was open is not known -- two readings of the string in flight differ on it, below --: the same SQLSTATE,
  `query rejected: the statements in flight when the session ended may have opened a transaction block, lost with it, or may
  have been committed (their outcome is unknown)`, a `rollback()` refused too.

That block is the last one of the session, the string in flight included:

- `COMMIT; BEGIN; ...` leaves the block its `BEGIN` opened, whose end never left; the string is told that its `COMMIT`'s
  outcome is unknown;
- a block a string in flight opened on an idle session and left open counts, `begin()` itself too;
- a string sent on an idle session that ended what it began (`BEGIN; ...; COMMIT`) leaves none, whether the server ran it or
  not. The doubt is its own, and the string is told it (08007); the next `COMMIT` or `ROLLBACK` has nothing to end and is
  sent, as in 3.3.0. A unit whose body sent that string answers with its doubt. Where an error of the server answered the
  string first -- a FATAL --, that error says nothing of its `COMMIT`: the next one says it, refused with 08007;
- a `COMMIT` or a `PREPARE TRANSACTION` that had something to end stays in doubt whatever follows it (`INSERT ...; COMMIT;
  ROLLBACK` committed). One that had nothing to end is in no doubt: a `COMMIT` right behind a `ROLLBACK`, one that begins a
  string on an idle session, one the server answered `ROLLBACK` because the block had failed.

**How a string is read.** As PostgreSQL reads it: its scanner's rules (literals, a literal continued past a newline in its
own mode, quoted identifiers, dollar quotes, comments), its grammar's split of the one Query message (a `;` inside
parentheses, or inside the `BEGIN ATOMIC ... END` body of a `CREATE FUNCTION` / `PROCEDURE`, ends nothing), and
`PREPARE <name> AS ...` is no block's end. A backslash in a literal and the end of a character depend on two settings,
`standard_conforming_strings` and the client encoding (a character of `SJIS`, `SHIFT_JIS_2004`, `BIG5`, `GBK`, `UHC`, `GB18030`
or `JOHAB` may hold the byte 0x5C, which is no backslash there): a string is read with both as the session had reported them
when it was sent, which is how the server read it, and the answer is exact. Where the session never reported one -- some
poolers -- a string in flight is read with both values of the first, and by each of those encodings that cuts it otherwise:
the answer is then the one that promises less. A prepared statement is its first statement, the one the server parsed.

Two things the client does not see. A configuration reload that changes one of the two settings while the session is idle:
PostgreSQL reads the next string with the new value and reports it at that string's end, so that one string is read here
with the former value. And a `COMMIT` prepared through the protocol (`prepare()`) then run by the SQL statement `EXECUTE` is
read as no end, and the refusal would say that nothing was committed: send it as `COMMIT`, or execute it by its name.

A string in flight is read once, when its session ends, in one pass and whatever its size, without an allocation: about 33
million instructions a MiB with a `COMMIT` at its end (2 ms on an Apple M4), 137 million at the worst text found, a
`; commit` in the data of every row (9 ms), twice that where the session never reported the settings.

A `BEGIN` answered first ends the record. 3.3.0 sent that `COMMIT`: PostgreSQL ended nothing, warned `25P01` and
answered `COMMIT`, and the program was told ok. The refused statement's failure is recorded before its callback runs:
`await()` reports it whatever the callback does. A block a unit or a stream opened is not this one: the unit or the last
stream out is told its loss itself (Huly QB-1283).

### `with_transaction` (coroutine sugar)

<!-- src: src/qbm/pgsql/with_transaction.h:271-337, tests/integration/api/coro-api.cpp:317-354 -->

`qb::pg::with_transaction(db, body)` wraps the begin → body → commit/rollback dance. It runs `BEGIN`, awaits your
`body(tr)` (which must return `qb::io::async::task<T>`), then `COMMIT`. It sends `ROLLBACK` when the body throws, when
one of its statements failed the block, and after a `BEGIN` or a `COMMIT` that failed only if the server left the block
open. It then returns a failed `Reply<T>`, or rethrows what the body threw, `qb::pg::transaction_abort` apart.

The unit is lazy. You can save `auto unit = qb::pg::with_transaction(db, body);` and await it later. The first argument is
the connection, or the `Transaction &` that a callback receives: the unit runs on that object's connection, and the object
may end first (Huly QB-1406). First awaited once the connection itself is destroyed, the unit answers the refusal every
statement gets then, and its body is never called (Huly QB-1439).

The unit owns its body until the unit has ended: a temporary is moved in, one given by name is copied, and
`std::ref(callback)` shares yours, to be kept alive until the unit has ended. A name whose copy may not be the same
callable does not compile, and the message says what to write. `std::move(callback)` or `std::ref(callback)` for a
type that does not copy, a `std::function`, a `mutable` lambda with a capture or an object whose call operator is not
const; `std::ref(callback)` for a polymorphic class that is not `final`, a CRTP base or a class that shares itself.

`with_transaction` also refuses a body its coroutine frame cannot align, copy or move. Name it and give
`std::ref(name)`. Even a moved polymorphic class that is not `final` or a moved CRTP base is refused because moving
through a base reference would take only the base. Share the object or pass the complete final class. A function given
by name stays a function reference. The call that makes the unit propagates exceptions from the copy or move. Keep a
shared body and what it reads alive until the unit completes or is destroyed. A view into an owned body expires with
the unit.
<!-- src: src/qbm/pgsql/with_transaction.h:339-431,492-506 -->

To abort a block from a statement failure without a noisy throw, raise `transaction_abort{reply.error()}` — the scope
rolls back and you get a failed `Reply` instead of an attempted `COMMIT` on an aborted transaction:

```cpp
#include <qbm/pgsql/pgsql.h>
#include <qb/io/async.h>

qb::io::async::task<int>
charge(qb::pg::tcp::database& db) {
    auto r = co_await qb::pg::with_transaction(
        db,
        [](qb::pg::detail::Transaction& tr) -> qb::io::async::task<int> {
            auto ins = co_await tr.execute(
                "INSERT INTO ledger(amount) VALUES (99) RETURNING amount");
            if (!ins.ok())
                throw qb::pg::transaction_abort{ins.error()};
            co_return 99;
        });

    if (!r.ok())
        co_return -1;          // rolled back; r.error() has the cause
    co_return r.result();      // committed; body's value
}
```

A `with_transaction(db, mode, body)` overload opens the block with a non-default `transaction_mode`. Inside the body,
`tr.query("…")` is a convenience alias for `tr.execute("…")` so `with_transaction` bodies read naturally.

To put a statement timeout on a `with_transaction` block, call `db.set_timeout(...)` **before** the
`with_transaction(...)` call — it arms the `BEGIN` that the scope opens (see [Statement timeout](#statement-timeout));
it has no effect on autocommit statements run outside a block.

> **A connection has one transaction.** Statements another coroutine sends on the same connection while a unit runs
> are inside the unit's block: committed with it, rolled back with it. A `COMMIT`, a `ROLLBACK` or a `BEGIN` sent from
> anywhere on that connection ends or opens the block for everyone on it. When a unit answers success, it commits what
> plain SQL left open on its own session -- another coroutine's `begin()` after the body ended the unit's own block
> included (rule 4 above); when it answers a failure, what is open is rolled back -- a COMMIT its body
> sent itself stands --; on a session it did not begin in its end sends nothing, and a block plain SQL left open on
> its own session, lost with it, is the unit's failure: never committed, or its outcome unknown when its COMMIT was in
> flight. The body holds the connection's own
> handle: what it sends after its link was lost goes on the next session, outside the unit -- the first statement on
> the lost link was answered with the loss, and a body that reads its replies stops there. A unit or a stream begun
> while another block is open or being opened never sends its BEGIN into it: at that BEGIN's turn the server's word
> says a block is open, and the unit is refused. A stream that finds a block open -- at its entry or at that turn --
> sends no BEGIN and is that block's guest, holding no seat among the streams. A stream knows the block its cursor lives
> in: once the client reads it as ended -- its owner's COMMIT or ROLLBACK, COMMIT AND CHAIN, a session's end, or, for
> the streams' own block, the connection's record of it ended -- nothing more of the stream is sent, and it is told so,
> with the rows it delivered (34000, the client's words, no server fields); a cursor closed under it while its block
> lives (CLOSE ALL, ROLLBACK TO SAVEPOINT) is the server's 34000. The streams' own block is ended by the streams alone,
> never by a unit's rule: the last one out's COMMIT or ROLLBACK, or the ROLLBACK of a destroyed frame, goes out only
> while the client reads the block as theirs -- never into a block another coroutine's string opened or chained. Not
> seen: ROLLBACK AND CHAIN later in a string, and for a guest ROLLBACK then BEGIN later in a string -- the stream's next
> FETCH fails that block; for the streams' own, their COMMIT or ROLLBACK then ends it. ROLLBACK TO SAVEPOINT then BEGIN
> in one string inside the streams' block reads as its end: nothing more of the streams is sent. A stream awaited in a
> unit's body ends before the unit's block. A unit that must be isolated has a connection of its own. To commit and go
> on inside a unit, use `COMMIT AND CHAIN`: the block stays the unit's.

> **Nesting.** Do not issue a second `BEGIN` on the same connection inside an open block — PostgreSQL does not support
> nested transaction blocks. `with_transaction` **rejects** this: a unit that starts on a connection in a transaction
> (`in_transaction()`) fails at once with a `client_error`, and so does one that finds a block open when its `BEGIN`
> gets its turn. Both are judged as the unit runs, not as it is made. It never sends a second `BEGIN` that
> PostgreSQL would warn `25001` on and silently flatten (the inner scope's COMMIT/ROLLBACK would end the *outer*
> transaction, losing isolation). Use savepoints for nested units of work.
<!-- src: src/qbm/pgsql/with_transaction.h:274-281,291-293, src/qbm/pgsql/transaction.h:538-541 -->

---

## Savepoints

<!-- src: src/qbm/pgsql/commands.h:1331-1354, src/qbm/pgsql/commands.h:2078-2104, src/qbm/pgsql/commands.h:247-520 -->

**Callback — open a savepoint sub-block:**

```cpp
tr.savepoint("sp1",
    [](qb::pg::transaction& inner) {
        inner.execute("INSERT INTO t(v) VALUES (1)",
                      qb::pg::discard_query, qb::pg::discard_error);
    },
    [](qb::pg::error::db_error const&) { /* savepoint body failed */ });
```

`savepoint` mirrors `begin`: it pushes a `SavePoint`/`EndSavePoint` pair that issues `SAVEPOINT name` and, on the way
out, `RELEASE SAVEPOINT name` (success) or `ROLLBACK TO SAVEPOINT name` followed by `RELEASE SAVEPOINT name` (body
failure). A successful rollback and release contain a child error: the savepoint's error callback fires once after
cleanup (including when the savepoint's success callback throws), the
outer callback block continues, and `await()` succeeds if the outer block commits with no earlier chain failure.
An earlier error in the same chain keeps its original status and message. A failure to create the savepoint,
roll back to it, or release it aborts the outer block. The `name` is **quoted as a SQL
identifier** (double-quoted, embedded `"` doubled, matching libpq's `PQescapeIdentifier`) before it enters the
simple-query string — on **both** the callback (`SavePointQuery` / `ReleaseSavePointQuery` / `RollbackSavePointQuery`) and coroutine paths — so a name
can never inject a second statement.
<!-- src: src/qbm/pgsql/commands.h:358-395,484-510, src/qbm/pgsql/transaction.cpp:158-173, src/qbm/pgsql/queries.h:749-766,808-811,849-852,890-893, src/qbm/pgsql/queries.cpp:229-237 -->

**Coroutine — explicit control:**

```cpp
auto sp  = co_await tr.savepoint("sp1");
auto ins = co_await tr.execute("INSERT INTO t(v) VALUES (1)");
if (!ins.ok())
    (void) co_await tr.rollback_savepoint("sp1");
else
    (void) co_await tr.release_savepoint("sp1");
```

**Name validation.** The coroutine `savepoint`, `release_savepoint`, and `rollback_savepoint` reject names that are
empty, longer than 63 characters, or contain anything other than alphanumerics and underscore
(`pg_savepoint_name_ok`, `src/qbm/pgsql/commands.h:1797-1806`). An invalid name returns a
pre-failed awaiter carrying `qb::pg::error::client_error` — no SQL is sent (`src/qbm/pgsql/commands.h:2078-2104`).
This pre-check is defense-in-depth on top of the identifier quoting above: even the callback path, which does *not*
pre-validate, cannot be made to inject SQL because the name is always quoted into a single literal identifier.

**API gap.** There are **no** callback overloads for `release_savepoint` / `rollback_savepoint` — only the `co_await`
forms. Inside a callback block, issue `RELEASE SAVEPOINT` / `ROLLBACK TO SAVEPOINT` through `execute` if you need them
on the fluent path.

---

## Isolation and transaction modes

<!-- src: src/qbm/pgsql/common.h:299-367, src/qbm/pgsql/common.cpp:103-128 -->

`qb::pg::transaction_mode` selects the isolation level and access flags rendered into the `BEGIN` statement:

```cpp
struct transaction_mode {
    isolation_level isolation = isolation_level::read_committed; // default
    bool read_only  = false;
    bool deferrable = false;  // only meaningful with serializable
};
```

`qb::pg::isolation_level` is `read_committed` (default), `repeatable_read`, or `serializable`. `to_string(mode)` emits
only the non-default tokens (`ISOLATION LEVEL …`, `READ ONLY`, `DEFERRABLE`), so a default-constructed mode produces a
plain `BEGIN`.

```cpp
using qb::pg::isolation_level;
using qb::pg::transaction_mode;

// Read-only serializable, deferrable (e.g. a long consistent report)
transaction_mode ro_serial{isolation_level::serializable,
                           /*read_only=*/true, /*deferrable=*/true};

// Callback
db.begin(on_ok, on_err, ro_serial);

// Coroutine
auto b = co_await db.begin(ro_serial);

// with_transaction
auto r = co_await qb::pg::with_transaction(db, ro_serial, body);
```

A read-only PostgreSQL transaction still permits writes to temporary tables; "read only" constrains writes to persistent
objects.

---

## Statement timeout

<!-- src: src/qbm/pgsql/transaction.h:1233-1258, src/qbm/pgsql/commands.h:1788-1796, src/qbm/pgsql/queries.h:625-658 -->

`set_timeout(qb::duration)` arms a PostgreSQL `statement_timeout` for **every later** `BEGIN` on this connection until you change it.
Each `begin()` (callback *or* coroutine) appends `; SET LOCAL statement_timeout = N` to the same simple-query
round-trip as `BEGIN`, so the limit is **transaction-scoped** and is cleared automatically at `COMMIT`/`ROLLBACK`.

```cpp
db.set_timeout(std::chrono::seconds{5}); // every later begin(), until changed
auto b = co_await db.begin();            // BEGIN ; SET LOCAL statement_timeout = 5000
```

> Call `set_timeout` before `begin()` or `with_transaction(...)`. The connection keeps the setting after the block ends.

Key facts to get right:

- The argument is a `qb::duration` (the canonical qb time model). It is truncated to whole milliseconds (
  `duration_cast<std::chrono::milliseconds>`); sub-millisecond precision is lost, and a positive value below 1 ms
  truncates to 0 and is therefore **omitted entirely** — no `SET LOCAL` is emitted.
- `set_timeout(qb::duration::zero())` or any zero/negative `qb::duration` disables the injection; new transactions fall
  back to the server default.
- For autocommit statements, issue `SET statement_timeout` as SQL.
- `get_timeout()` returns the stored value as a `qb::duration` (millisecond-rounded). `qb::duration::zero()` means none.
- This is a **server-side per-statement limit**, not a socket idle timeout and not the connect deadline. For the connect
  deadline, see [connection.md](./connection.md).

> Do not reach for retired time aliases here. The API is `qb::duration`. Tokens such as `qb::Timestamp`, `qb::Duration`,
`qb::TimePoint`, `to_timestamp(`, or `to_time_point(` are removed from the framework and must not appear in your code.

---

## LISTEN / NOTIFY

<!-- src: src/qbm/pgsql/transaction.h:1012-1076; src/qbm/pgsql/pg_notify_sql.h:25-92; qbm/pgsql/src/qbm/pgsql/pgsql.h:433-450,5667-5672,7217-7537 (in that order: notification; on_incoming_notify; notify_consumer / notify_cb_consumer / notify_co_consumer) -->

### Publishing (NOTIFY)

`notify` builds safe `NOTIFY "channel" [, $tag$payload$tag$]` SQL. It quotes the channel as an identifier and chooses
a dollar-quote tag whose first closing match follows a nonempty payload, even if its suffix overlaps the closing tag.
Backslashes and quotes stay literal under either `standard_conforming_strings` setting. Any connection can
publish, including the consumer itself. An empty payload omits the payload clause; payloads
with `notify_payload_max_bytes` (8000) bytes or more are rejected locally with a `client_error` before SQL is queued.
The bound counts bytes: 7,999 bytes are accepted, 8,000 are rejected. The local error uses the existing
`code == "00000"` and does not publish a notification or make the connection unusable. A payload or a channel that holds
a null byte is refused the same way, by its name and the byte's place; so is the channel of a `listen` or an `unlisten`.
The callback form invokes its error callback and rethrows; the coroutine form returns a failed `Reply<void>`.
<!-- src: src/qbm/pgsql/pg_notify_sql.cpp:92-108; src/qbm/pgsql/error.cpp:146-157; src/qbm/pgsql/commands.h:1699-1717,2137-2139 -->

```cpp
// Callback
db.notify("jobs", "id=42", qb::pg::discard_query, qb::pg::discard_error);

// Coroutine → Reply<void>
auto r = co_await db.notify("jobs", "id=42");
if (!r.ok()) { /* r.error() */ }

// No payload
if (!co_await db.notify("jobs")) co_return;
```

### Subscribing (LISTEN / receiving)

`listen`, `unlisten`, and `unlisten_all` register and clear channel subscriptions on a connection (each has both a
callback overload and a `co_await` → `Reply<void>` form). Subscribing
alone is not enough — you must give the connection somewhere to deliver inbound `NOTIFY` messages:

- A plain `database` only **logs** an inbound `NOTIFY` unless you set
  `on_incoming_notify(std::function<void(qb::pg::notification&&)>)`.
- `qb::pg::tcp::notify_co_consumer` is a `database` subtype that adds an `on_notify(cb)` callback **and** a bounded
  queue you drain with `co_await sub.receive()`.
- `qb::pg::tcp::notify_cb_consumer` delivers to its `on_notify(cb)` callback only: no queue, so nothing is dropped
  (until 3.3 it was an alias of `notify_co_consumer`, Huly QB-1092).

A delivered `qb::pg::notification` carries `server_backend_pid`, `channel`, and `payload` — and `kind`: in a
`notify_co_consumer`'s stream an element can be a gap marker (`kind == qb::pg::notification_kind::gap`) instead of a
NOTIFY (Huly QB-111).

```cpp
#include <qbm/pgsql/pgsql.h>

qb::io::async::task<void> consume() {
    qb::pg::tcp::notify_co_consumer sub{/* dsn */};
    if (!co_await sub.connect(/* dsn */))
        co_return;
    if (!(co_await sub.listen("jobs")).ok())
        co_return;

    // Resolves to std::optional<notification>; std::nullopt once the
    // connection is down (disconnect(), or a loss no run recovers).
    while (auto n = co_await sub.receive()) {
        if (n->kind == qb::pg::notification_kind::gap) {
            // A hole: n->gap.reason (reconnect / overflow), n->gap.lost.
            // Resynchronise from the table -- the connection is ready.
            continue;
        }
        // n->channel, n->payload, n->server_backend_pid
    }
}
```

**The listened channels survive a reconnection** (Huly QB-111). `listen()`, `unlisten()` and `unlisten_all()`
maintain the connection's set when the server confirms them, and every new session replays it before any other query
— a `LISTEN` written as SQL is not tracked. PostgreSQL does not replay the NOTIFYs a session missed, so a reconnection
is a hole, reported when the new session is ready and before any of its notifications: a gap marker in the
co-consumer's stream (`gap.reason == qb::io::gap_reason::reconnect`), `on_gap(qb::io::gap_info)` on the callback
consumer. The order is qbm-redis's — the hole, then what the new session received while it was handshaking (held until
then), then `on_connected` — so the reader that learns of the hole can query the connection at once. An explicit
`disconnect()` ends the session: the set is forgotten, and a later `connect()` replays nothing and marks no hole.

The stream holds 8192 elements by default. On overflow the newest NOTIFY is dropped, `on_notify_dropped(cb)` (if set)
is invoked, otherwise a warning is logged — and the drops are a hole too: ONE marker (`overflow`, `gap.lost` the
coalesced drops) precedes the next notification the stream takes, or ends what the reader drained. The stream ends
only when the connection is `down`: `receive()` yields what it holds, then `std::nullopt`. After a `connect()` from
`down`, `receive()` serves the new connection, unread notifications first.

---

## Pitfalls

- **Callback completion needs a running loop.** A fluent `db.begin(...)` enqueues work and returns immediately; if
  nothing turns the qb-io loop, the block never runs. Inside an actor the `VirtualCore` drives it; in a standalone test,
  drain with `await()` or `qb::io::async::run_sync(...)`.
- **No `commit(cb, err)`.** The callback path commits/rolls back through the implicit `End` command; only the coroutine
  path has explicit `commit()`/`rollback()`.
- **A failed transaction must be rolled back.** PostgreSQL parks a session in the "failed transaction" state (
  `ReadyForQuery` `'E'`) after an in-block error; the client does **not** auto-`ROLLBACK`. Issue `ROLLBACK` (or let
  `End`/`with_transaction` do it) before sending new commands.
- **A lost connection fails every pending query automatically.** You do **not** write a disconnect handler. The built-in
  `Database::on(qb::io::async::event::disconnected)` handler calls `fail_all_pending(...)` on the root transaction (through
  `fail_all_pending_counted`, `qbm/pgsql/src/qbm/pgsql/pgsql.h:6951`, which also counts each drained query), which drains every queued query and pending sub-transaction so suspended `co_await`
  awaiters resume with `client_error("database disconnected")` instead of hanging forever.
  See [connection.md](./connection.md) (Fail-all-on-disconnect).
- **Statement timeout below 1 ms vanishes.** A sub-millisecond `set_timeout` truncates to 0 and emits no `SET LOCAL`.
  Use whole-millisecond durations.
- **Savepoint names are validated only on the coroutine path.** Callback `savepoint` does not pre-validate the name; an
  illegal identifier surfaces as a server error from PostgreSQL instead of a client-side `client_error`. It is still
  **injection-safe** either way — the name is quoted as a SQL identifier on both paths (see *Savepoints* above), so an
  unvalidated name is at worst a rejected identifier, never a second statement.
- **Coroutine results are snapshots.** `Reply<resultset>` owns a `deep_snapshot()`; do not assume it aliases the
  transaction's live buffers, and conversely do not hold a `resultset&` from a callback past the callback's return.
- **Overlapping `query_stream` calls share one transaction.** A session has a single transaction, so streams that
  overlap on one connection do **not** each open one: the first `BEGIN`s, later ones join, and the last one out commits
  — or rolls back if *any* of them failed — only while the client reads that block as theirs: a block another
  coroutine's string opened or chained is left to that coroutine (one string is not seen: see queries.md). Who enters
  a block -- yours included --, and what an abandoned block leaves: [One connection, one block](#one-connection-one-block).
  See [queries.md](./queries.md) (`query_stream`).

---

## See also

- [actors.md](./actors.md) — a transaction inside a `qb::Actor`, and why `with_transaction` must not be wrapped in a cancellation wrapper
- [connection.md](./connection.md) — establishing the `database`, the connect deadline (vs statement timeout)
- [queries.md](./queries.md) — `execute`, prepared statements, parameter binding
- [results.md](./results.md) — reading `resultset` rows and fields
- [error_handling.md](./error_handling.md) — `db_error`, SQLSTATE, `status`, the `Error` command
- [types.md](./types.md) — PostgreSQL ↔ C++ type mapping (timestamps map to `qb::wall_time`)
