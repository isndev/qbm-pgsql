# Connecting to PostgreSQL

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

How `qb::pg::tcp::database` (and, under `QB_HAS_SSL`, `qb::pg::tcp::ssl::database`) parses a connection string, opens an
asynchronous TCP socket, authenticates, optionally upgrades to TLS, and what happens to in-flight work when the link
drops.

**Prerequisites:** [README.md](../README.md) (install, `qb_load_modules`, `qbm::pgsql`) — **See also:
** [actors.md](./actors.md), [transaction.md](./transaction.md), [queries.md](./queries.md), [error_handling.md](./error_handling.md), [testing.md](./testing.md)

---

## Summary

A database client is a single object. Construct it (optionally with a connection string), then start the handshake with
`connect()`, which returns an awaiter — there is no blocking `bool connect()`. Drive the awaiter with `co_await` inside
a coroutine, or with `qb::io::async::run_sync(...)` from synchronous code. Authentication (cleartext, MD5, or
SCRAM-SHA-256) runs on the event loop. The awaiter returns `true` once the connection is ready. It waits for the
first `ReadyForQuery`, the optional `set_handshake()` hook and any LISTEN replay. It returns `false` on failure.
The same object *is* the root transaction (see [transaction.md](./transaction.md)), so once connected
you call `execute`, `prepare`, `begin`, and friends directly on it.

Inside an actor, the handshake belongs in `onInit()` and the awaiter is driven by `co_await` — the actor is not started
until it resolves, so nothing is served against a half-open connection:

```cpp
// In a qb::Actor. See actors.md for the surrounding class and its shutdown.
qb::io::async::task<bool> onInit() override {
    registerEvent<qb::KillEvent>(*this);
    _db = std::make_shared<qb::pg::tcp::database>();
    co_return co_await _db->connect("tcp://user:secret@localhost:5432[mydb]");
}
```

Outside one — a `main()`, a test fixture, a migration CLI — there is no loop running yet, so you drive the same awaiter
yourself with `run_sync`, which pumps *your* thread until it resolves:

```cpp
#include <qbm/pgsql/pgsql.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/async/coroutine/utils.h>

qb::io::async::init();
qb::pg::tcp::database db;
if (!qb::io::async::run_sync(db.connect("tcp://user:secret@localhost:5432[mydb]"))) {
    // handshake failed — see db error state / error_handling.md
}
```

<!-- src: qbm/pgsql/tests/integration/connection/connection-lifecycle.cpp:74-78 -->

Every `run_sync` on this page is the second case. Inside an actor it blocks the `VirtualCore` instead of your own
thread, and nothing reports it — [actors.md](./actors.md#bridging-to-synchronous-code) has the mechanism.

The handshake `connect()` drives, end to end:

```mermaid
sequenceDiagram
    participant C as qb::pg::database (client)
    participant S as PostgreSQL server
    opt TLS — tcp::ssl alias
        C->>S: SSLRequest
        S-->>C: S (accept) / N (reject), then TLS handshake
    end
    C->>S: StartupMessage (user, database)
    S-->>C: AuthenticationRequest (cleartext · MD5 · SCRAM-SHA-256)
    loop SCRAM-SHA-256 — multi-step
        C->>S: client-first / client-final
        S-->>C: server-first / server-final
    end
    S-->>C: AuthenticationOk
    S-->>C: ParameterStatus · BackendKeyData · ReadyForQuery
    Note over C: connect() resolves true once ready<br/>(ReadyForQuery, optional hook, LISTEN replay)<br/>(false on failure · default 10 s deadline)
```

---

## Concepts

### The client object and its aliases

The implementation type is `qb::pg::detail::Database<QB_IO_, NotifyDerived>`. You almost never name it; use the
transport aliases in `qb::pg::tcp`:

| Alias                        | Transport                            | Availability                      |
|:-----------------------------|:-------------------------------------|:----------------------------------|
| `qb::pg::tcp::database`      | `qb::io::transport::tcp` (cleartext) | always                            |
| `qb::pg::tcp::ssl::database` | `qb::io::transport::stcp` (TLS)      | only when `QB_HAS_SSL` is defined |

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:7611,7638 (in that order: tcp::database; tcp::ssl::database) -->

The transport is a **compile-time** choice baked into the alias. The connection string scheme (`tcp`, `ssl`, `socket`)
does **not** switch it: a `tcp://…` string on a `tcp::ssl::database` still negotiates TLS, and an `ssl://…` string on a
`tcp::database` does **not**. Pick the alias for the security you want; the scheme only feeds host/port resolution.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:1696 -->

There are also `notify_cb_consumer` / `notify_co_consumer` aliases for dedicated LISTEN/NOTIFY clients;
see [queries.md](./queries.md).

### `connection_options`

Every connection is configured through `qb::pg::connection_options`, defined in [`src/qbm/pgsql/common.h`](../src/qbm/pgsql/common.h). You
rarely build it by hand — a connection string is parsed into it — but these are the fields it carries:

| Field                | Type              | Meaning / default                                                                                                 |
|:---------------------|:------------------|:------------------------------------------------------------------------------------------------------------------|
| `alias`              | `qb::pg::dbalias` | optional label, empty by default. `generate_alias()` sets it to `user@uri[database]`                                           |
| `schema`             | `std::string`     | transport scheme from the connection string (`tcp`, `socket` or `unix`, …)                                        |
| `uri`                | `std::string`     | `host:port` for TCP, `/path/to/socket` for a Unix socket                                                          |
| `database`           | `std::string`     | target database name                                                                                              |
| `user`               | `std::string`     | role used for authentication and the startup message                                                              |
| `password`           | `std::string`     | secret for cleartext / MD5 / SCRAM auth                                                                           |
| `connect_timeout`    | `qb::duration`    | the deadline of one attempt, whole; **default 10 s**                                                              |
| `ssl_verify`         | `ssl_verify_mode` | TLS certificate verification level: `none` (encrypt only, **default**) or `full` (verify chain + host); see below |
| `ssl_root_cert`      | `std::string`     | PEM CA file/dir trusted IN ADDITION to the system store (libpq `sslrootcert`); lets `full` validate a private CA    |
| `ssl_cert`, `ssl_key`| `std::string`     | PEM client certificate + private key for mutual TLS (libpq `sslcert`/`sslkey`); **both** required to take effect    |
| `keepalive_interval` | `int`             | seconds between TCP keepalive probes; **0 = disabled (default)**                                                  |
| `keepalive_probes`   | `int`             | unanswered probes before the socket is considered dead; default 3                                                 |
| `keepalive_idle`     | `int`             | idle seconds before the first probe; default 60                                                                   |
| `channel_binding`    | `channel_binding_mode` | SCRAM channel binding, libpq's: `disable`, `prefer` (**default**, every build), `require`; see below |
| `require_auth`       | `std::string`     | the authentication methods accepted, libpq's list (`password,md5,...` or `!md5`); **empty = any (default)** |

<!-- src: qbm/pgsql/src/qbm/pgsql/common.h:172-238 -->

`connect_timeout` is a `qb::duration` (the framework's `std::chrono`-based duration). A non-positive value falls back to
the 10 s default. It bounds each attempt WHOLE, from its beginning to ready: the transport connect, the wait for the
previous link's end when a callback of this connection is on the stack, and the whole handshake — authentication, the
hook and the LISTEN replay — share ONE deadline, counted from the moment the attempt is accepted (the `co_await` of a
`connect()` or of an adoption, the start of each attempt of a run) and never started again for a step (Huly QB-1284;
through 3.3.0 the transport and the handshake each had the whole of it). A `RetryPolicy` with its own `connect_timeout` uses that for its
attempts, the same way; zero or less there means the connection's own (Huly QB-111). `cancel()` and `cancel_async()`
read the connection's `connect_timeout`, never a policy's, capped at 2 s.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:1626-1635 -->

> The connection string carries `user`, `password`, `database`, the `host:port` and, after the database, the parameters
> `channel_binding`, `require_auth` and `ssl_verify` (`[app]?ssl_verify=full&channel_binding=require`, below). The
> remaining fields (`connect_timeout`, the TLS material, keepalive) are **not** expressed in the string — set them on a `connection_options`
> struct and pass it to the `connect(connection_options)` overload, or use the dedicated methods (
`connect(qb::duration)`,
`enable_keepalive(...)`). For TLS verification:
>
> ```cpp
> auto opts = qb::pg::connection_options::parse("tcp://user:secret@db:5432[app]");
> opts.ssl_verify    = qb::pg::ssl_verify_mode::full;   // verify chain + hostname
> opts.ssl_root_cert = "certs/internal-ca.pem";         // OPTIONAL: validate against a PRIVATE CA
> opts.ssl_cert      = "certs/client.pem";              // OPTIONAL: client certificate for mutual TLS
> opts.ssl_key       = "certs/client.key";              //           (ssl_cert + ssl_key together)
> if (!co_await db.connect(opts)) co_return;   // ssl:// database; a bad CA/cert/key path fails the connect CLOSED
> ```
>
> Under the hood the `ssl://` database builds a value-semantic `qb::io::ssl::Context` from these options
> (system trust by default; `ssl_root_cert` adds a private CA; `ssl_cert`+`ssl_key` present a client
> certificate) and hands it to the async STARTTLS connector — so custom-CA and client-certificate (mTLS)
> auth now work over PostgreSQL's `SSLRequest` upgrade.

### Connection string and user-defined literals

`connection_options::parse(std::string const&)` reads the connection string. Its general form is:

```text
[alias=]scheme://[user[:password]@]host[:port][database][?name=value&...]
```

| Part            | Notes                                                                                 |
|:----------------|:--------------------------------------------------------------------------------------|
| `alias=`        | optional leading label, e.g. `readonly=tcp://…`                                       |
| `scheme`        | `tcp`, `ssl`, or `socket` (used to build the `qb::io::uri`; see the alias note above). `unix` is `socket` spelled as qb-io spells it: the two are one everywhere, and through 3.3.0 only `unix` connected |
| `user:password` | credentials, `@`-separated from the host                                              |
| `host:port`     | port optional; PostgreSQL default is `5432`. An IPv6 address is written without brackets and with its port, the last `:` beginning it: `tcp://user:pass@::1:5432[db]` (3.3.0 and since). In brackets (`[::1]:5432[db]`, `[::1][db]`) it is refused, naming that form -- 3.3.0 read `::1` as the database --; with no port (`::1[db]`) it is refused too: its last group is read as the port, and what is left is no address (3.3.0 connected nowhere). Where what is left is an address, it is not refused: `2001:db8::1:5432[db]` is `2001:db8::1`, port 5432 -- always write the port |
| `[database]`    | database name in **square brackets** — this module's convention, not a libpq URI      |
| `?name=value&…` | after the database, libpq's URI parameters: `channel_binding` (`disable`, `prefer`, `require`), `require_auth` (libpq's list), `ssl_verify` (`none`, `full`: on a type that makes no TLS -- `tcp::database`, a socket -- `full` is refused before any link, naming the TLS type, in the string and on the struct alike, as `channel_binding=require` is; the exception is an adopted transport on the TLS type, whose link and TLS handshake are the caller's: `ssl_verify` is not applied to it); white space may follow. Any other text after the database, an unknown name, a value that is not one or a name given twice is refused, naming it (3.3.0 accepted and ignored any text there) |

What a connection string cannot carry -- it has no escaping: in the user, a `:` (it ends the user), an `@` or a `[`; in the password, an `@` or a `[`; in the database, a `]`, a `=` or a `?`; and white space anywhere before the `]`, which is stripped, as through 3.3.0 (`tcp://us er:pa ss@...` reads the user `user` and the password `pass`). A `=` in the user and the password is theirs, sent as written, and a socket's path that begins with `/` keeps its own; elsewhere before the `]` it ends the optional alias or is refused, naming the place -- the host and port, with or without credentials before them, a second alias, the brackets --, as a `?` in the host and port or inside the brackets is: parameters are read after the `]` only. A host with no `[database]` after it, or a `[database]` with no `]`, is refused too (3.3.0 dropped the host, or the database's name, and accepted the string). `connection_options`' fields carry any byte: a user name or a password a string cannot carry is set on the struct.

A connect form given a string it refuses -- `connect(dsn)`, `connect(dsn, raw_io)`, `connect_with_retry(dsn, policy)` -- answers `false` at once and never throws: on a connection that is idle or down, `error()` names the refusal; on a READY connection, and while a connection, a handshake or a run is in progress, the session, the attempt and `error()` are left as they are -- `error()` is that session's word, or that attempt's -- and the refusal is logged, naming the parameter and its place; `connection_options::parse()` on the same string throws, naming it, as the `_pg` literal does. `connect()` with options decides at its call what it answers: on a ready connection, `true` only under equal options -- `require_auth` compared as the list it parses to, order and blanks making no difference --; while another connection, handshake or run is in progress, `false` -- its options cannot be applied --, even when awaited after that handshake made the session ready (Huly QB-1283).

Examples, including the two user-defined literals — `_pg` builds a `connection_options`, `_db` builds a `dbalias`:

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

// Parse to connection_options with the _pg literal:
connection_options opts = "readonly=tcp://user:password@localhost:5432[analytics]"_pg;

// Unix-socket form:
connection_options sock = "socket:///tmp/.s.PGSQL.5432[analytics]"_pg;

// A short alias with the _db literal:
auto label = "analytics"_db;
```

<!-- src: qbm/pgsql/src/qbm/pgsql/common.h:283,693,715 -->

For TLS, the example DSNs use a `tcp://` scheme and let the chosen alias (`tcp::ssl::database`) drive the SSLRequest
negotiation. A plain `tcp://…` string is fine for an SSL client.
<!-- src: qbm/pgsql/tests/shared/test_config.hpp:11-13,39-43 -->

### Construct, then connect

You can pass the connection string to the constructor (it parses into the stored options but does **not** connect), or
pass it to `connect()`:

```cpp
qb::pg::tcp::database db("tcp://user:secret@localhost:5432[mydb]");  // stores options
// ... later, on the I/O thread:
if (!co_await db.connect()) co_return;                          // uses the stored options
```

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:4971-4979 (the explicit Database string ctor) -->

The `connect()` overloads, all returning `connect_awaiter`:

| Overload                                                      | Behavior                                                                     |
|:--------------------------------------------------------------|:-----------------------------------------------------------------------------|
| `connect()`                                                   | connect using the stored `connection_options`                                |
| `connect(qb::duration timeout)`                               | same, with a deadline for the whole attempt overriding `connect_timeout`     |
| `connect(std::string const& dsn)`                             | the string defines this connection's options (its parameters included; what it does not carry is the default, but a keepalive `enable_keepalive()` set, below), then connect |
| `connect(connection_options opts)`                            | the struct defines this connection's options (e.g. to set `connect_timeout` or the TLS material), then connect |
| `connect(std::string const& dsn, transport_io_type&& raw_io)` | adopt an already-connected transport (e.g. from a pool) for the first connection and run the handshake on it; `dsn` still names the session, and a reconnection dials it. On `tcp::ssl::database` the caller must have run the SSLRequest and the TLS handshake: the link's verification is the caller's, `ssl_verify` is not applied to it -- the one exception to its rule. Busy or ready when the call is made: refused there, the transport closed at the call, `false` whenever it is awaited (Huly QB-1096, QB-1284) |
| `connect(connection_options opts, transport_io_type&& raw_io)` | the adoption under `opts`: an adopted transport can be required to bind, or restricted to a method, without a DSN; the options travel with the transport and are installed with it |
| `connect_with_retry(RetryPolicy policy)` (a `task<bool>`, also DSN-first and options-first) | the policy's attempts, each a whole handshake, until ready, refused or spent: the run ends on a verdict of authentication, from any of its three parties -- the server's on this connection (its credentials or its database refused: class 28, 3D000), this connection's on the server (its link did not finish the exchange the options require: a signature that does not verify, a final message before this link's proof, an exchange skipped; or, by what it offers, cannot: `channel_binding`, `require_auth`), the application's (its handshake hook refused) --; everything below or beside authentication fails the attempt and the policy decides (the link refused or lost, a certificate the client refuses, 53300, 57P03, a message the protocol does not allow at that point). What bounds those retries is the policy's `max_attempts` alone: unlimited by default (-1), each wait growing from `initial_delay` (100 ms) to `max_delay` (30 s) -- a server that breaks the protocol at every attempt is retried for as long as the policy allows (Huly QB-1286) |

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:5152-5295,5551-5616,5297-5399 (in that order: four connect overloads; the transport overload; connect_with_retry) -->

Each form's argument defines the options of THAT connection, a conninfo string's model: a string form after
`connect(options)` does not keep the earlier options, whatever they set. The options change only while the connection is
idle or down; on a ready connection a form with options -- a struct or a string -- answers `true` only when the session
was made under equal options (every field but the alias), else `false` at once, the session left as it is and the field
that differs logged (3.3.0 answered `true`, `ssl_verify` included); the forms without options answer `true`. Equal
means equal to those its connect was given: `enable_keepalive()` changes none of them (options that carry the keepalive
it set are equal too), nor does a reconnection.

A `connect()` kept in a variable may be awaited more than once, and each `co_await` answers of the connection as it is
then (Huly QB-1342). A form with options keeps them for all of them: on a ready connection it compares them, as above; on
a connection that is idle or down it connects under them, and they become the connection's when that attempt begins
(Huly QB-1284). Two calls made one after the other and awaited later each ask for their own, and a call that is never
awaited leaves the connection's options as they were. While a connection, a handshake or a run is in progress every form
answers `false`; a form with options that was MADE then, when it could not apply them, answers `false` at each `co_await`
until one finds the connection ready.

A transport serves once. Made on a connection that is idle or down, an adoption keeps it until its `co_await`, and it is
never adopted under the options of another call. Made on a ready connection, or while a connection, a handshake or a run
is in progress, the adoption is refused at the call, its transport closed there, and a `disconnect()` before the
`co_await` does not make it eligible again -- make the call once the connection is down. Awaited once another call has
begun or made a session, it closes its transport and answers `false`, and so it does awaited again.

`connect_with_retry(options, policy)` is a task: it owns its options from the call, and installs them when its run
begins, at its first resumption.
`connect_with_retry(dsn, policy)` owns a copy of its string the same way -- made by the call, read when the task first
runs, and judged there as `connect(dsn)` judges it --, so a task made from a temporary string and awaited in a later
statement is well defined (through 3.3.0 the task kept a reference to the caller's string).

```cpp
auto first  = db.connect(options_a);   // idle: each call keeps its own options
auto second = db.connect(options_b);
if (!co_await first) co_return;        // connects under options_a
bool same = co_await second;           // false: the session was made under options_a
db.disconnect();
if (!co_await second) co_return;       // connects under options_b
```

Through 3.3.0 the options were written when the call was made: a program that made a `connect(dsn)` it did not await,
to set what a later `connect()` dials, gives the string to the constructor, or to the call it awaits.

There is **no** callback overload for `connect` (unlike `execute` / `prepare`). Use one of:

- `co_await db.connect(...)` inside a coroutine, or
- `qb::io::async::run_sync(db.connect(...))` from synchronous code (tests and bootstrap paths).

```cpp
// Coroutine form:
qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
    bool ok = co_await db.connect("tcp://user:secret@localhost:5432[mydb]");
    // ...
}());
```

<!-- src: qbm/pgsql/tests/integration/connection/connection-lifecycle.cpp:139-150 -->

The awaiter resolves `true` once the connection is **ready** — authentication, the first `ReadyForQuery`, the hook
installed with `set_handshake()` and the replay of the listened channels all ran — and `false` when the attempt failed,
was refused or was superseded by `disconnect()`; the connection is then `down`, and `down_reason()` and `error()` say
why. Re-awaiting a ready connection resolves `true` at once; a connect while a connection, a handshake or a
reconnection run is in progress resolves `false` at once. Until 3.3 it resolved at `AuthenticationOk`, before the
first `ReadyForQuery` — a server that refused the session after authentication (3D000) still reported success (Huly
QB-111).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:5103-5149 (connect_awaiter await_ready / await_suspend / await_resume) -->

---

## Startup and authentication

After the TCP socket is connected, the client switches to the PostgreSQL protocol, starts its read/write watchers, and
sends the **startup message**: protocol version 3.0 plus null-terminated `user` and `database` name/value pairs (and any
client options).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:1969-1970,2001,2760-2776 (in that order: switch_protocol + start, in install_link_; send_startup_message, there too; create_startup_message) -->

The server then drives one of the supported authentication exchanges, handled in `on_authentication`:

| Server request                      | Client response                                                                                                                                             |
|:------------------------------------|:------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `Authentication OK` (0)             | mark the session authenticated, apply keepalive settings, queue the replay of the listened channels (the connection is ready after the first `ReadyForQuery`, the hook and the replay) |
| Cleartext (3)                       | send the password in a `PasswordMessage`                                                                                                                    |
| MD5 (5)                             | send `md5` + salted `md5(md5(password+user)+salt)`                                                                                                          |
| SCRAM-SHA-256(-PLUS) (10 / 11 / 12) | negotiate channel binding → client nonce → **verify the server nonce extends it** → PBKDF2 salted password → client proof, then verify the server signature |
| anything else                       | a refusal naming it: "the server asks for <it> authentication (code <n>), which this client does not implement"                                             |

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (on_authentication) -->

SCRAM-SHA-256 is the modern PostgreSQL default and is fully implemented, with **both** mutual-authentication checks RFC
5802 requires: (1) the server's combined nonce must begin with the exact client nonce and extend it (rejected before any
proof is derived — guards against a man-in-the-middle or replay that does not faithfully continue our exchange), and (2)
the server signature (`v=`) in the `AuthenticationSASLFinal` message is recomputed and compared **constant-time** on the
raw HMAC bytes. This second check is **enforced**: once a SCRAM exchange has started, `AuthenticationOk` is **refused**
unless that server signature verified — an impersonating server or active MITM that skips (or fails) `SASLFinal` and
sends a bare `AuthenticationOk` is rejected, not trusted, because the client's own proof leaks nothing that would stop
it — a refusal: `down(handshake_refused)`, never retried. The exchange is a state machine of ONE link, libpq's four
states (none, client-first sent, proof sent, finished), held in one object MADE with every link -- at its install, the
single choke point all connect paths funnel through: a `connect()`, an adoption, a reconnection run -- and DESTROYED
where that link ends: lost, refused, disconnected, an attempt that failed (with no link, both observers below read
false):
`AuthenticationSASLContinue` is accepted only after this link's client-first and a second `AuthenticationSASL` during
an exchange is refused (libpq's "duplicate SASL authentication request"), as is any other request once this link's
client-first has left -- a cleartext or an MD5 one is answered with nothing --, a second `AuthenticationSASLFinal` after
one that verified, an `AuthenticationSASL` that names no mechanism, a request cut short, and, once this link has answered
a password request (cleartext or MD5), any request but `AuthenticationOk` -- messages the protocol does not allow there:
the attempt fails, nothing more is sent, the run's policy decides --. One further request is allowed, as libpq allows it:
a cleartext one after a cleartext one, answered with the same password -- PostgreSQL's PAM method asks once for each
prompt of its stack (Huly QB-1378); before `AuthenticationOk` the options' verdict is read first, for every request and in every state: a method
`require_auth` forbids ends the run, after an answered password and inside an exchange too -- an `AuthenticationSASL`'s
method is the mechanisms it names; `AuthenticationSASLFinal` only after this link's proof, its signature
verified against the keys this exchange derived -- with none the client refuses by its own rule, a verdict of
authentication that ends a run --; each refusal names the message and the state. Nothing an earlier link's exchange kept -- its state, its keys,
its nonce, its gs2 header -- is read on a later link (Huly QB-1286). The exchange keeps the protocol's order: after
`AuthenticationOk` no authentication request is answered; a `ReadyForQuery` before it is refused when it arrives, and so
is a `NegotiateProtocolVersion` that answers nothing this client asked: it asks for protocol 3.0, a case in which
PostgreSQL's startup code (`ProcessStartupPacket`) sends one for the protocol options it does not know alone. A program
that sent such an option -- a name that begins with `_pq_.`, given to `set_startup_option()` -- gets a session that goes
on without it, with a warning in the log; a message that names no option, one this client did not send or another major
version, a second one, one cut short -- a name without its final null byte included -- and one that holds more than the
names it counts are refused, as in libpq 18's `pqGetNegotiateProtocolVersion3` (libpq 17 fails
the connection on every such message). A server-first message is read as RFC 5802 writes it -- `r=`, `s=`,
`i=` in that order, a mandatory extension `m=` refused, the salt base64, the count with no leading zero -- and refused
before any proof is computed; the proof is made over the server-first as received, and a
final message that carries `e=` is refused with the server's value in the text. GSS/SSPI/Kerberos, an SCM credential, a SASL
mechanism other
than SCRAM-SHA-256 and other schemes are **not** implemented: since 3.4 each is a refusal that names it --
`down(handshake_refused)`, never retried (Huly QB-1283) --, and so are SCRAM-SHA-256-PLUS offered on a link that is not
TLS, whatever else is offered ("the server offers SCRAM-SHA-256-PLUS on a connection that is not TLS: refused, whatever
else it offers (a proxy may have stripped the encryption)": libpq's rule; 3.3.0 answered `n,,` beside SCRAM-SHA-256) and
SCRAM-SHA-256-PLUS offered on a TLS link that gives no end-point hash, with SCRAM-SHA-256 beside it or alone ("the
server offers SCRAM-SHA-256-PLUS, which needs the TLS end-point hash, and this link gives none: no server certificate, a
certificate whose signature has no digest of its own (Ed25519 is the common case), or one whose digest cannot be
computed"; see channel binding below). A build without OpenSSL refuses SCRAM and MD5 the same way, naming the SASL
mechanisms the server offered. A malformed server-first message (including a mismatched nonce) throws; the throw is
contained at the `noexcept` `onMessage` boundary, which drops the connection (`protocol`): the attempt fails with "the
client could not answer the server's authentication: <what>" (a plain `connect()` resolves `false`, a run tries again) —
it does **not** call `std::terminate`. A server-final message that is malformed, or whose signature does not verify, is
a verdict of authentication: `down(handshake_refused)`, and no other attempt. An authentication request once the startup
is settled -- under the hook, or on a
ready session -- is a protocol violation: the link ends (`protocol`), unanswered, and `error()` reads the loss,
`database disconnected`, as for bytes the protocol refuses.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (auth_exchange: the state machine of one link, made in install_link_ and ended with the link; answer_authentication_: each message in its state; scram_read_server_first; on_unhandled_message: NegotiateProtocolVersion); qbm/pgsql/src/qbm/pgsql/pgsql.h:1975,3626-3630,3507-3508 (in that order: the exchange made in install_link_; AuthenticationOk refused without a verified server signature; the throw of a request once the startup is settled) -->

During the start-up the server's messages are the start-up's, and nothing else, as libpq's: before AuthenticationOk an
authentication request, an ErrorResponse or a NegotiateProtocolVersion; from AuthenticationOk to the first
ReadyForQuery, BackendKeyData, ParameterStatus, NoticeResponse, NotificationResponse, an ErrorResponse and the
ReadyForQuery. A notification comes there from PostgreSQL 17 on, when a login event trigger listens: it is delivered
once the session is ready. Any other message fails the attempt as a protocol violation that names its type ("a
CommandComplete before AuthenticationOk: a protocol violation"), and nothing of it -- nor of anything read after it on
that link -- is applied: no transaction status, no parameter, no notice or notification handed to the application, no
backend key. A reconnection run tries again on a new link (Huly QB-1286).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:1342-1409,1475-1493,6798-6807 (in that order: startup_admits_; fail_startup_on_ and fail_startup_; the gate in on(message)) -->

Before AuthenticationOk a message has a length bound too, libpq's: 2 000 octets for an authentication request or a
NegotiateProtocolVersion, 30 000 for an ErrorResponse, the length field counted. A longer one fails the attempt from its
header, and nothing of it is collected: a peer that has proven nothing yet cannot make the client hold a message of the
protocol's 256 MiB. And a server that asks for SCRAM when no password is configured is refused before the exchange begins
("the server asks for SCRAM-SHA-256 authentication, and no password is configured": `down(handshake_refused)`), as libpq
does: PostgreSQL stores no empty password, so no attempt could succeed, and a proof made with an empty one would let any
peer pass for the server. The key an exchange derived from the password is cleared once the server's signature is
verified; the password itself stays with the connection, for its next link (Huly QB-1378).
<!-- src: qbm/pgsql/src/qbm/pgsql/pg_types.h (PG_STARTUP_MAX_MESSAGE_BYTES, PG_STARTUP_MAX_ERROR_BYTES); qbm/pgsql/src/qbm/pgsql/pgsql.h (startup_refuses_length_; negotiation_refusal_; answer_authentication_: the empty password; auth_exchange::finish) -->

The password goes to the SCRAM key derivation as written: this client applies no SASLprep (RFC 4013), which libpq applies and PostgreSQL applies when it derives a role's keys. An ASCII password is unchanged by it; a password that the normalisation would change -- characters outside ASCII that it maps or removes -- derives keys the server does not hold, and such a role cannot log in with this client (set an ASCII password, or one SASLprep leaves as it is). The iteration count the server sends is accepted from 1 to 1 000 000 (`kMaxScramIterations`); a larger one, or one that is not a plain decimal number with no leading zero, fails the attempt before any proof is computed: each iteration is an HMAC on the event loop, so an unbounded count would hold every actor of the core.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (kMaxScramIterations, scram_validate_iteration_count) -->

The `AuthenticationOk` row in the table above is therefore conditional: it lets the session go on *only after* the
mutual-auth gate is satisfied for a SCRAM handshake.

**Channel binding (SCRAM-SHA-256-PLUS).** Over TLS, the client parses the mechanisms the server offers and, when it sees
`SCRAM-SHA-256-PLUS`, negotiates **`tls-server-end-point` channel binding** (RFC 5929): a hash of the server certificate
is mixed into the SCRAM proof, binding the authentication to this exact TLS channel. An active man-in-the-middle holding
valid credentials cannot relay it onto another channel — the bound proof would not verify. The gs2 cbind-flag follows
RFC 5802: `p=tls-server-end-point` when bound; `y` over TLS when the server did *not* advertise `-PLUS` (so the server
can detect a downgrade that stripped it); `n` on a cleartext link, and there alone (where SCRAM-SHA-256 is offered
alone: -PLUS offered on a link that is not TLS is refused). Over TLS, `-PLUS` advertised and
no end-point hash to bind with is a **refusal** since 3.4 (Huly QB-1283), `SCRAM-SHA-256` advertised beside it or
not: `down(handshake_refused)`, no SASL answer sent. The link gives no hash when the server sent no certificate, a
certificate whose signature has no digest of its own (Ed25519), or one whose signature algorithm names a digest OpenSSL
cannot compute -- the peer's choice, on a link whose certificate the client does not verify by default; a `y` there is
what a server that advertised `-PLUS` must fail (RFC 5802 §6 -- PostgreSQL answers 28000, "SCRAM channel binding
negotiation error"; what the client sent through 3.3 on a link with no hash), and an `n`, which a server accepts, would
let whoever answers the TLS handshake relay the exchange unbound. libpq fails that link too. **Over TLS, a server that
presents an Ed25519 certificate cannot be authenticated with SCRAM under the default `channel_binding`**: RFC 5929
defines no end-point hash for a
signature with no digest of its own, PostgreSQL computes none and offers `-PLUS` on every TLS link, and the client
refuses (through 3.3 it bound with a SHA-256 of the certificate, which PostgreSQL ends with an error of its own). libpq
connects to such a server over TLS only with `channel_binding=disable`, and so does qbm-pgsql since 3.4
(`connection_options::channel_binding = channel_binding_mode::disable`, below).
This closes one row of the SCRAM table by name, nothing more: on an unverified link the same party can ask for a
cleartext or an MD5 password instead, which the client answers on any link unless `channel_binding =
channel_binding_mode::require` or a `require_auth` list forbids it -- the TLS channel itself stays unprotected until
`ssl_verify_mode::full` verifies the
server. Negotiation is automatic; check the result with `db.used_channel_binding()` -- it, and `scram_authenticated()`,
describe the CURRENT link's exchange: finished, and bound (false on a trust session after a bound attempt); the exchange
ends with its link, so both read false when there is no link.

**`channel_binding` and `require_auth` (libpq's, since 3.4; Huly QB-1283).** Two fields of `connection_options`,
appended after 3.3.0's (no field of 3.3.0 moves; a positional initialisation of 3.3.0's fields compiles as it did), set
on the struct or carried by the connection string -- `[db]?channel_binding=require&require_auth=scram-sha-256` -- and
validated: the string at parse, the struct at `connect()`, before anything is sent; an unknown value, a mixed or
repeated `require_auth` list is a refusal that names the option and its value, never a default.
- `channel_binding` is an enumeration, `channel_binding_mode`, as `ssl_verify` is: `disable` never binds --
  SCRAM-SHA-256 with the gs2 header `n,,` (the client does not support
  binding), so a server whose certificate gives no end-point hash (Ed25519) is reachable over TLS; a server that offers
  SCRAM-SHA-256-PLUS alone is refused. `prefer`, the default in every build, is the behaviour above, unchanged (in a
  build without TLS it binds nothing, as libpq's `disable`, its default there). `require` refuses
  the session unless SCRAM-SHA-256-PLUS completes with a binding: a server that asks for a cleartext or MD5 password,
  for SCRAM without -PLUS, or that sends AuthenticationOk with no SASL exchange is refused before the client answers
  it; on a link that is not TLS (`tcp::database`) `connect()` is refused before anything is sent (this client's choice:
  libpq's documentation does not say when it fails there), and in a build without TLS it is refused naming the build.
- `require_auth`: a comma-separated list of the methods the client accepts -- `password` (cleartext), `md5`,
  `scram-sha-256`, `gss`, `sspi`, `oauth` (SASL OAUTHBEARER), `none` (the server asks for no authentication), libpq's
  names -- or of their negations (`!md5`: every method but those); positive and negative entries do not mix. Empty, the
  default, accepts any method. A request outside it is refused BEFORE the client answers it: no password, no SASL
  response leaves; a SASL request is the method of the mechanism the client would run (SCRAM when offered, else
  OAUTHBEARER), and a method the list allows that this client does not implement (`gss`, `sspi`, `oauth`) is refused all
  the same. An AuthenticationOk after an unfinished SCRAM exchange is refused whatever the list (the mutual-auth gate
  above). Spaces around the commas are ignored: this client's leniency, which libpq's documentation does not state.
- Each connect form's argument defines the options of THAT connection: `connect(connection_options, raw_io)` and
  `connect_with_retry(connection_options, policy)` give an adoption and a run their options without a DSN (above).
- A refusal by either is the handshake's refusal (`down(handshake_refused)`, never retried); its text names the option,
  its value and what the server asked (`require_auth=password: the server asked for md5 authentication, which it does
  not allow`; `channel_binding=require: the server asked for password (cleartext) authentication, which binds no
  channel`).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (on_authentication, answer_authentication_: the gs2 cbind-flag negotiation and cbind_input; used_channel_binding; auth_options_refusal_, auth_request_refusal_); qbm/pgsql/src/qbm/pgsql/common.h (connection_options::channel_binding, require_auth); qb/src/qb/io/tcp/ssl/socket.cpp (tls_server_end_point) -->

---

## TLS

TLS is **not** a pgsql-specific build option. It follows the framework-wide `QB_HAS_SSL`, which is auto-detected from
OpenSSL. When OpenSSL is present, `QB_HAS_SSL` is defined and the `qb::pg::tcp::ssl::database` alias exists; when it is
absent, the build is cleartext TCP only and that alias does not compile.
<!-- src: qbm/pgsql/CMakeLists.txt:55-65 -->

TLS is PostgreSQL's in-band negotiation (STARTTLS-style), not a separate port or scheme. The whole exchange is **fully
asynchronous** — driven by the event loop, never blocking it:

1. The client connects the plain TCP socket (async).
2. It sends the 8-byte **SSLRequest** packet (length 8, request code `80877103` / `0x04D2162F`).
3. The server replies with one byte: `S` (proceed with TLS) or `N` (decline).
4. On `S`, the client drives the TLS handshake on the same fd (event-loop pumped) and continues the PostgreSQL startup
   over the encrypted channel.

This runs through qb-io's generic opportunistic-TLS primitive,
`qb::io::async::tcp::starttls_connect<Socket, Negotiator>()` — a first-class connector capability that any STARTTLS
protocol can reuse (the pgsql side provides `qb::pg::detail::postgres_ssl_negotiator`). There is **no** blocking `send`/
`recv`/`SSL_connect` on the connect path.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (transport_awaiter, postgres_ssl_negotiator); qb/src/qb/io/async/tcp/connector.h (starttls_connect) -->

> **A secure database requires TLS.** If the server declines SSL (`N`), the connect **fails** —
`qb::pg::tcp::ssl::database` is encrypt-or-nothing (libpq `sslmode=require` semantics). For cleartext, use the plain
`qb::pg::tcp::database`, which never sends an SSLRequest. (This replaces an earlier `N` "fallback" that produced an
> unusable handle-less `ssl::socket`.)

```cpp
#ifdef QB_HAS_SSL
#include <qbm/pgsql/pgsql.h>

qb::pg::tcp::ssl::database db;
bool ok = qb::io::async::run_sync(db.connect("tcp://user:secret@db.internal:5432[mydb]"));
#endif
```

<!-- src: qbm/pgsql/tests/integration/connection/connection-ssl.cpp:116-127 -->

> **Server-certificate verification is OFF by default.** `ssl_verify` defaults to `ssl_verify_mode::none` (≈ libpq
`sslmode=require`): the link is encrypted but the server's certificate chain and hostname are **not** validated, and the
client logs `QB_LOG_WARN` once per TLS client specialization across actor cores. Note the scope: SCRAM-SHA-256
mutual auth (enforced — see [Startup and authentication](#startup-and-authentication)) still authenticates the *server*
even here; it is the TLS channel itself and any non-SCRAM auth that stay unprotected against an active MITM. Set
`ssl_verify = ssl_verify_mode::full` (≈ libpq `verify-full`) on the options before connecting to enable qb-io's chain +
> hostname verification — checked during the handshake, before any data flows, so a verification failure aborts the
> connect, and `error()` says why: `connection / TLS handshake failed: certificate verify failed: self-signed certificate`.
> A handshake that fails for another reason names it the same way, where TLS gave one; a port nobody listens on is told the
> first words alone. libpq's intermediate `verify-ca` (chain without hostname) is intentionally not offered: it accepts a valid
> certificate issued for a *different* host, leaving an active-MITM window. `disable`/`prefer` map to the transport
> choice — `tcp::database` never sends an SSLRequest; `tcp::ssl::database` requires TLS.
<!-- src: qbm/pgsql/src/qbm/pgsql/common.h:128-147,197; qbm/pgsql/src/qbm/pgsql/pgsql.h:1580-1589,1708-1722 -->

---

## Connection lifecycle

### Health check and keepalive

`is_connection_alive()` returns `false` if the client is not connected, otherwise inspects the socket's `SO_ERROR`. It
performs **no** wire round-trip, so a half-open or silently dropped connection can read as alive until a keepalive probe
or the next query fails.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:5796-5827 (is_connection_alive) -->

TCP keepalive is configured through `connection_options` or
`enable_keepalive(int interval, int idle = 60, int probes = 3)`. Settings are applied to the socket **after** the
connection is established (on `Authentication OK`); calling `enable_keepalive` before connecting only stores them, and
calling it on a live connection applies them at once. What `enable_keepalive` set last holds for every later link, whichever
`connect` form or reconnection run makes it: a string carries none and leaves it, as options without one do; options
that carry one (`keepalive_interval` past 0), given while the connection is idle or down, take its place when their
connect begins -- unless `enable_keepalive` was called after that call was made, which is then asked for last (3.3.0
lost what `enable_keepalive` had set at every `connect` given a string or options). A keepalive that came with options
ends with them: the next string, or options without one, drop it. An `interval` of 0 leaves keepalive disabled on
the next links; a live one keeps what it has.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:5757-5778,3635,6716-6765 (in that order: enable_keepalive; applied on AuthenticationOk; apply_keepalive_settings) -->

```cpp
qb::pg::tcp::database db;
db.enable_keepalive(/*interval=*/10, /*idle=*/60, /*probes=*/3);  // stored now, applied on connect
if (!co_await db.connect("tcp://user:secret@localhost:5432[mydb]")) co_return;
```

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:5757-5778 (enable_keepalive) -->

### Connection introspection

Once connected, three read-only accessors expose what the server reported during the handshake. They are local lookups —
no wire round-trip — and map onto the corresponding libpq calls:

| Accessor                                 | Returns                                                                                                                                                                                                                                                                          | libpq equivalent    |
|:-----------------------------------------|:---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|:--------------------|
| `parameter_status(std::string_view key)` | `std::optional<std::string_view>` — the value of a server `ParameterStatus` report (e.g. `"server_version"`, `"server_encoding"`, `"client_encoding"`, `"TimeZone"`, `"standard_conforming_strings"`, `"application_name"`), or `std::nullopt` if the server never sent that key | `PQparameterStatus` |
| `server_version()`                       | `int` — the server version as a libpq-style integer: `16.2 → 160002`, `9.6.24 → 90624`; `0` if `server_version` is unknown                                                                                                                                                       | `PQserverVersion`   |
| `backend_pid()`                          | `int` — the backend process id captured from `BackendKeyData` at connect time (the same PID `cancel()` targets), or `0` if not connected                                                                                                                                         | `PQbackendPID`      |

```cpp
if (!co_await db.connect("tcp://user:secret@localhost:5432[mydb]")) co_return;
if (db.server_version() < 140000)
    log_warn("server is older than PostgreSQL 14");
if (auto tz = db.parameter_status("TimeZone"))
    log_info("server TimeZone = " + std::string(*tz));
int pid = db.backend_pid();  // 0 until connected
```

The returned `std::string_view` from `parameter_status` is valid only while this connection is alive.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6002-6015,6017-6024,6047-6089 (in that order: parameter_status; backend_pid; server_version) -->

### Statistics and the query hook

`db.stats()` returns a `qb::pg::stats` snapshot by value: monotonic `std::uint64_t` counts since the object was
constructed — two snapshots give a rate, and a reconnect resets nothing — and the duration of the last query that was
sent. `db.on_query_complete(fn)` calls `fn` once per completed query with a `qb::pg::query_info`: its kind, statement or
savepoint name, SQL text when the client has it, duration, outcome and error (Huly QB-115).

| Field                    | Counts                                                                                                    |
|:-------------------------|:----------------------------------------------------------------------------------------------------------|
| `queries` / `errors`     | Round trips completed / those that failed — a query refused locally or drained by a disconnect included   |
| `bytes_sent` / `bytes_received` | PostgreSQL protocol bytes each way, the handshake included (TLS framing excluded)                   |
| `notifications_received` / `notifications_dropped` | NotificationResponse messages, and those a `notify_co_consumer`'s bounded channel refused |
| `prepared_hits` / `prepared_misses` / `prepared_evicted` | Named executions found / refused by the statement cache, and the statements it evicted (and closed) |
| `prepared_replans`       | Statements re-prepared because the server reported their cached plan stale (0A000 after a DDL, Huly QB-114) |
| `reconnects` / `gaps`    | Ready connections after a lost link / gap markers emitted by a notification consumer |
| `last_query_duration`    | Send-to-completion time of the last query that left the client                                            |

```cpp
db.on_query_complete([](qb::pg::query_info const &q) {
    if (!q.ok && q.error)
        metrics.count_error(q.kind, q.error->code);          // SQLSTATE
    metrics.observe(q.kind, q.duration);                      // zero when the query was never sent
    // q.sql may carry literal values (ALTER ROLE ... PASSWORD): never log it raw
});
auto s = db.stats();
log_info("pg: " + std::to_string(s.queries) + " queries, " + std::to_string(s.errors) + " errors");
```

A query is one round trip of the serial queue: `query_kind::simple` (`execute(sql)`, `query(sql)`, LISTEN, COPY…),
`prepare`, `execute`, `begin`, `commit`, `rollback` and the three savepoint kinds. The callback forms of `begin()` and `savepoint()` report distinct block and savepoint kinds.
The coroutine forms, `with_transaction` and `query_stream` report these commands as `simple` with the text in `sql`.
The inline `query(sql, args...)` is a
`prepare` then an `execute`. The hook runs on the connection's thread as the query completes, before the query's own
callback or awaiter; it must not drive the connection, its views die with the call, and an exception escaping it is
contained and logged. Without a hook a completion pays one predictable branch; the duration costs one clock read per
query on a busy connection, because the instant a ReadyForQuery is handled both ends one query and stamps the next.
<!-- src: qbm/pgsql/src/qbm/pgsql/stats.h:31,50,75 (in that order: query_kind; query_info; stats); qbm/pgsql/src/qbm/pgsql/pgsql.h:5715-5721,5738-5741,2871-2873,2882-2895 (in that order: stats; on_query_complete; clock_now; count_query) -->


### Prometheus snapshot adapter

Include `<qbm/pgsql/metrics.h>` explicitly and describe a value returned by `db.stats()`:

```cpp
qb::metrics::snapshot snapshot;
qb::metrics::describe(snapshot, db.stats(), {{"connection", "catalog"}, {"core", "1"}});
```
<!-- src: qbm/pgsql/src/qbm/pgsql/metrics.h:21 -->

The twelve integer fields become exact `qb_pgsql_<field>_total` counters. The last sent
query's duration becomes `qb_pgsql_last_query_duration_seconds`, a gauge in seconds;
its initial zero is unobserved, not a measured zero-duration query. There is no reconstructed
histogram, no hook installation and no added query-path instrumentation.
A registry source can call this adapter synchronously on the connection's core. Keep its
`source_handle` after the database member, so it unregisters before the database is destroyed.
Use distinct stable connection/core labels; do not expose SQL or credentials. Equal labels
are summed during canonicalization, unsuitable for unrelated last-duration gauges.

### Cancelling a running query

`cancel_async()` and `cancel()` abort the query currently executing on the connection. Because the link is a single
serial stream busy with the in-flight statement, the cancel travels **out of band**: it opens a short-lived second
connection and sends a PostgreSQL `CancelRequest` built from the backend PID + secret captured at connect time
(`BackendKeyData`). The server aborts the running statement, which surfaces to the awaiting caller as an ordinary
`db_error` with `sqlstate::query_canceled` (57014) — the connection itself stays usable.

```mermaid
sequenceDiagram
    participant App as caller (timer coroutine / actor)
    participant Live as live connection (parked on the query)
    participant C2 as out-of-band socket (TLS on a secure database)
    participant S as PostgreSQL server
    App->>C2: co_await cancel_async() — async connect, STARTTLS when secure
    C2->>S: CancelRequest (backend PID + secret from BackendKeyData)
    S-->>Live: abort the running statement
    Live-->>App: db_error sqlstate::query_canceled (57014)
    Note over C2: 16-byte packet, no reply — best-effort
```

Both mirror libpq's `PQcancel`: **best-effort** (the request is a 16-byte packet, no reply), returning `true` if the
request was sent, `false` if the client never finished a handshake (no key yet) or the out-of-band socket failed — a
`false` does not prove the query survived. Fire it from another execution context than the parked `co_await` — a timer
coroutine, a separate actor, a second connection watching `pg_stat_activity`:

```cpp
// A named coroutine: its database reference is a parameter stored in the frame.
qb::io::async::task<void> cancel_after(qb::pg::tcp::database &db) {
    co_await qb::io::async::sleep(std::chrono::seconds(2));
    co_await db.cancel_async(); // suspends while the cancel connection comes up; the loop keeps running
}

// Abort a query that runs too long: a watchdog coroutine on the same loop.
qb::io::async::coro_scheduler().spawn(cancel_after(db));
auto r = co_await db.query("SELECT slow_report()");
if (!r.ok() && r.error().sqlstate == qb::pg::sqlstate::query_canceled)
    handle_timeout();
```

<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6422-6463,6465-6558 (cancel; cancel_async) -->

**`cancel_async()` (Huly QB-113) is the form to reach for.** It drives the cancel connection through the same async
connector the session connects through — `qb::io::async::tcp::connect` for a plain database, the STARTTLS connector with
`postgres_ssl_negotiator` for a secure one (SSLRequest, the server's `'S'`, the TLS handshake, exactly like the session)
— with the coroutine suspended meanwhile, then writes the 16 bytes non-blocking. So it reaches a `hostssl`-only server,
and it **never falls back to plaintext**: a server that declines SSL on the cancel connection fails the cancel, the rule
the session's own connect applies. Its connect budget is `cancel()`'s (`connect_timeout` capped at 2 s), but a slow
or unreachable endpoint costs the caller's coroutine that budget, never the loop.
For the packet write, native TLS `WANT_READ` waits on readability alone; native TLS otherwise waits on writability,
as a plain write does. A custom secure transport without native TLS state retains the combined read/write fallback.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6543-6554 -->

> **`cancel()` blocks the calling thread.** It opens a second connection and sends the `CancelRequest`.
> Connect and send each get up to 2 s. A shorter positive `connect_timeout` limits each step.
> On the event loop, use `co_await db.cancel_async()`.

> The `cancel()` connection is **plaintext** even when the main link is SSL. A server that mandates SSL on every
> connection (`hostssl`-only) will reject it — `cancel_async()` negotiates TLS on a secure database. For a server-side
guard that needs no client action, set a `statement_timeout` (or the client
`set_timeout`, see [transaction.md](./transaction.md)).

### Disconnect and reconnect

`disconnect()` is terminal — `down` with `down_reason::user`, or, on a connection that is already `down` (a lost
link, a refused handshake, a run that gave up), with the reason it has; whatever the reconnection policy — and ends
the session:
the listened channels are forgotten, and a later `connect()` replays nothing (Huly QB-111). It marks the connection
down immediately, so new queries are refused. Callback commands receive one
connection error; coroutine calls return failed replies. Outside a completion callback, it fails
in-flight and queued work and completes teardown before returning — `on(disconnected)` has run and the watcher is
stopped — without a loop pass, so it is safe from a coroutine body. From inside a query or fluent `.then` / `.error` callback,
queued failures run when that callback returns, preserving its transaction owner; teardown follows message dispatch.
Coroutines awaiting failed queries resume on the caller's next pass. Until 3.3, `disconnect()` ran a nested loop pass,
which aborted a debug build when called from a coroutine (Huly QB-253, QB-627).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:7049-7142,7158-7188 (disconnect; end_session_) -->

The **same** object can call the ordinary `connect()` overloads after `disconnect()` without a preparation step: the connector opens a fresh socket,
clears stale I/O buffers and protocols before installing that transport, and performs a new handshake. This is tested
with a query that was still queued when the old connection closed. The per-backend state is reset at the same point:
the new session starts with an empty prepared-statement cache, so a statement prepared on the old backend is refused
client-side with a `client_error` (the log names the statement) until it is prepared again — until Huly QB-1095 a bare reconnect kept the cache, and
such an `execute(name)` failed on the server with 26000. `prepare_reconnect()` remains available to close the old fd
before the next `connect()`. Do **not** call it while SQL is still queued on this object — drain or fail the queue
first.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:1952-2017 (install_link_); qbm/pgsql/tests/integration/connection/connection-lifecycle.cpp:262-292 (ReconnectWithoutPrepareReconnectIsUsable) -->
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6990-7047 (prepare_reconnect) -->

```cpp
ASSERT_TRUE(qb::io::async::run_sync(db.connect(dsn)));
db.disconnect();
db.prepare_reconnect();
ASSERT_TRUE(qb::io::async::run_sync(db.connect(dsn)));
```

<!-- src: qbm/pgsql/tests/integration/connection/connection-lifecycle.cpp:180-195 -->

The helper is optional for a reused client and unnecessary for a newly constructed client.

**A link is installed only once the previous one's teardown is over, and never under a completion callback (3.4,
Huly QB-1278, QB-1283).** A query callback runs inside the read dispatch of its connection's link, an error callback
of a lost link inside that link's teardown, and some callbacks outside both: the client's own refusal of a statement
it does not know is called back from `execute()` itself, a fluent `.then()` on an idle connection from its own call,
the failure callbacks of the work a `disconnect()` drains from that `disconnect()`. A `connect()` begun in any of
them -- after the callback's own `disconnect()`, or because the link is gone -- opens its transport from the loop, as
always; when the callback then runs the loop itself, the new link waits: no link is installed, and no session
started, while a completion callback of the connection is on the stack, whoever called it, nor while the old link's
teardown is owed or running. Until 3.4 one was: under the read dispatch, the buffers and the io state were reset
under the dispatch that was still reading them; under a callback called outside it, the new session's first
ReadyForQuery destroyed the Transaction that owns the callback -- a use-after-free, in 3.3.0 too.

What a completion callback may and may not do with the connection's lifecycle follows from it:

- it may `disconnect()`: the work queued fails when the callback returns, the teardown runs in the call or right
  after the dispatch;
- it may BEGIN a `connect()` -- spawn the coroutine that awaits it, after its `disconnect()` or on a connection it
  finds `down`: the attempt goes on once the callback has returned, and the connection comes up then;
- it must not AWAIT that `connect()` to its end (`run_sync(db.connect())`, a loop run until it answers): the wait is
  bounded by the attempt's own deadline, `connect_timeout`, at which the attempt fails -- `false`, no StartupMessage
  sent, `error()` reading `connection timeout: a completion callback of this connection had not returned at the
  attempt's deadline` (or `... the last link's teardown was not over at the attempt's deadline`). It gets `false`
  after that deadline, never a link under itself. The attempts of a reconnection run, and an adoption
  (`connect(dsn, raw_io)`), wait the same way. That deadline is the attempt's ONE deadline, counted from the moment it
  was accepted: the transport, this wait and the handshake share it, the wait having what the transport left and the
  handshake what the wait left, so a callback that waits gets `false` one deadline after its call (Huly QB-1284). A
  wait the deadline ends is over whatever holds the link then: an attempt let go as its deadline falls installs
  nothing, `error()` reading `connection timeout: the attempt's deadline fell while it waited for the last link's
  teardown or for a completion callback of this connection`.
  An expired wait ends as an attempt that failed: `down` with `down_reason::peer` for a plain `connect()` or an adoption
  (the peer was reached; what held the link was the client's own callback), one more attempt for a run -- `on_retry`,
  the back-off, and at the end `reconnection attempts exhausted -- the last attempt: connection timeout: ...`. An
  attempt that waits holds a transport already made (TCP, and TLS for a secure database) idle for up to that deadline; a
  server may close it meanwhile (PostgreSQL's `authentication_timeout`), and the attempt then fails as a lost link;
- it must not DESTROY its `Database`: the frames under the callback still write to it when the callback returns. It may
  OWN it: what a callback captured ends once those frames have returned (below);
- the error callback the client calls from `execute()` itself -- its own refusal of a query it cannot send -- may throw:
  the exception reaches the caller of `execute()`, and the queue goes on as if the callback had returned (a second
  refusal reached as it goes on, whose callback throws too: the caller gets that later exception).
  Under a handler of the connection's read dispatch -- the refusal reached when an earlier query's answer is read, or
  from an `execute()` made in `on_notify` or `on_notice` -- nothing more is sent from there: the exception leaves at
  once. Where it reaches qb-io it ends the link; a handler that contains it (`on_notify`, `on_notice`) returns to a
  session that goes on, and what was queued behind the refusal leaves then -- a refusal reached there whose callback
  throws too is contained and logged, and the queue goes on. The error callback of the query in flight
  that throws at a `disconnect()` or at a link's loss stops neither, and leaves neither: both contain it and log it,
  as they do what a callback of the queued work throws -- nothing a callback throws leaves `disconnect()`, which a
  cleanup path may call (Huly QB-1284; through 3.3.0 it left `disconnect()`, the session half ended). Nor does an
  allocation refused meanwhile: every failure callback is called, once, and the next
  session sends nothing of the one before (Huly QB-1283).

Three hooks may destroy their `Database`: `on_connected`, the policy's `on_retry`, and `on_down` when it ends a
`connect()`, a `connect_with_retry()` or a reconnection run that did not reach `ready` -- the connection reads nothing
of itself after them (Huly QB-1283) --, and only when no callback of this connection is on the stack under them: a
drained or completion callback that runs the loop (`qb::io::async::run_sync()`, `qb::io::async::run()`, an `await()` on
another connection) resumes the coroutine that tells them, and a destruction there frees the connection under that
callback. An `await()` made outside every callback and pumping on the connection when such a hook destroys it returns at
once, false (`the connection was destroyed while this await() waited`), and reads nothing of it again. A hook that
destroys its connection destroys its own closure (`on_connected`, `on_down` are the connection's members; `on_retry`'s
is the run's copy): touch nothing it captured afterwards. No other hook or callback may, as no completion callback may:
`on_disconnected`, `on_down` told at a link's loss or by a `disconnect()` (inside the teardown, or the call that ended
the link), `on_notice`, `on_query_complete`, the handshake hook, and a notify consumer's `on_notify`, `on_gap`,
`on_notify_dropped` and `on_pg_notify_*` -- qb-io's dispatch, or the connection itself, reads the object after them (as
in 3.3.0). Defer the destruction past the callback -- `qb::io::async::defer([&db] { db.reset(); })` -- and let nothing
run the loop until every callback and hook of this connection on the stack has returned -- the drain, the teardown and
its hooks included: the deferred destruction runs at the tail of the next loop pass ANYONE runs, which a loop run by any
of them would be (`async::callback(fn)` without a delay would run it inline). A Debug build stops where a completion or
failure callback, or a handler of the connection's read (`on_notice`, a notify consumer's), destroys it directly, and says
so (Huly QB-1363).

What a callback captured may be the last reference to its `Database` (Huly QB-1351): with
`db->execute(sql, [db](auto &&...) { ... }, qb::pg::discard_error)`, `db` a `std::shared_ptr`, the connection lives as
long as its last statement. So nothing the connection was given ends under one of its own calls: a callback that was told
its result, a hook or a policy that was replaced or taken off, the sink or the source of a COPY. It ends

- told from the loop -- an answer, a lost link --, in the same pass, after the pass's other handlers, before what
  `qb::io::async::defer()` queued, and before an `await()` made outside every callback returns; that `await()` answers
  false (`the connection was destroyed while this await() waited`) when the connection went with the callback;
- told inside a call the program makes -- a `disconnect()`, an `execute()` that is refused, a setter such as
  `on_down({})` --, as the last step of that call. Read nothing of the connection after such a call, and chain nothing on
  what it returns, when the callback may own the connection. A call that an exception leaves is over all the same: what
  waited for it has ended when the program catches it.

A callback made under another one ends with the outermost. One whose type is trivially destructible -- no capture, or
`this`, pointers, integers -- ends with its statement, as an awaited statement does.
<!-- src: qbm/pgsql/src/qbm/pgsql/ended_callables.h (ended_callables) -->

The queue does not advance under such a callback either: the query queued behind it leaves when it has returned.
`prepare_reconnect()` does nothing there, nor while a link is still installed (under a failure callback of a
`disconnect()` made outside a callback): what it would reset is still read by the frames under the callback, and the
teardown that is owed releases the descriptor. One callback is not of that kind: the error callback of a query refused
at once because the connection is not ready (`connection is not established`) runs from the call that submitted it, with
nothing of the connection under it -- a `connect()` awaited there goes through.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (link_free_awaiter, link_installable_, release_link_waiters_, attempt_, process_query) -->

### Reconnection: the contract

A connection reports where it stands in qb-io's vocabulary (`qb/io/reconnect.h`, Huly QB-111), the one qbm-redis
uses: `state()` is `idle` → `connecting` → `handshaking` → `ready`, and from `ready` either `reconnecting` →
`handshaking` → `ready` again, or `down` — terminal, with `down_reason()` saying why: `user` (`disconnect()`), `peer`
(the server closed or reset the link, could not be reached, or answered the start-up with an error another attempt may
not get, `57P03` say), `protocol` (a message the parser refused, or one the protocol does not allow at that point of the
start-up), `retries_exhausted` (a run spent its policy) or `handshake_refused`. `is_connected()` is `state() == ready`.

**The handshake runs on every connection, the first one included, before it is ready:** authentication and the first
`ReadyForQuery`, then the hook installed with `set_handshake()`, then the replay of the listened channels. The hook
is where a session gets what it needs — a `SET`, the statements the program executes by name — because a reconnection
lands on a new backend that has none of them:

```cpp
db.set_handshake([](qb::pg::handshake_session &hs) -> qb::io::async::task<bool> {
    if (!(co_await hs.execute("SET search_path TO app")).ok())
        co_return false;                                            // refuses: down(handshake_refused)
    co_return (co_await hs.prepare("user_by_id", "SELECT name FROM users WHERE id = $1")).ok();
});
```

The connection refuses work submitted outside `ready` (`connection is not established`, Huly QB-917) — qbm-redis holds
it instead — so the hook writes through the `qb::pg::handshake_session` it is handed, never through the connection. The
session queues only while its own handshake runs: a copy kept past it fails every query with `"handshake over"`, and
no other coroutine can slip a query past the gate while the hook is suspended. The attempt's deadline covers the hook,
and so do the loss of its link, a `disconnect()` and the connection's destruction: a hook that has not returned when
one of them ends its attempt is cancelled -- its coroutine destroyed where it waits --, and `connect()` answers `false`
at the caller's next loop pass. A hook that awaits a query of its own session is resumed by that query's failure first,
and goes on to where it next waits, or to its end: the same at a loss, at the deadline and at a `disconnect()` -- held
by two things, the hook let go after the work in flight was failed and its end deferred behind what was queued. The
destruction is made from the loop, once no coroutine of the thread is executing -- a millisecond after its handshake
went on, at the earliest --, so a hook that something else had made ready by then runs until it next waits, and a hook
that runs the loop from its own body is never destroyed under it. A hook that had not begun is not started, and the hook
of a run whose awaiting coroutine is destroyed goes with that run: at once when the run is destroyed from outside any
coroutine, from the loop when it is reclaimed from a drain (`with_deadline()`, `when_any()`). So a hook let go may still
be alive, until it can be destroyed, while the next attempt's hook runs -- two hooks of one connection at once; the
first one's session refuses, what its closure captured does not. "No coroutine of the thread is executing" is qb-io's
answer for the thread's scheduler: a hook resumed by ANOTHER scheduler's drain that runs the loop from its body is
destroyed under it -- keep a hook's frames on the thread's scheduler. The hook must not destroy the connection (the
hooks that may are listed with the completion callbacks' rule). What a cancelled hook had begun elsewhere is its own to
undo: keep it in objects whose destructors do (Huly QB-1283).

**A refusal is terminal; anything else is one more attempt.** SQLSTATE class 28 (credentials, authorization) and
3D000 (the database does not exist), a SCRAM server proof that does not verify, a build without OpenSSL asked for SCRAM
(the SASL mechanisms offered named) or MD5, a server that asks for SCRAM when no password is configured, an authentication
request the client does not implement (Kerberos V5, an
SCM credential, GSSAPI, SSPI, a SASL mechanism other than SCRAM-SHA-256: "the server asks for <it> authentication (code
<n>), which this client does not implement"), SCRAM-SHA-256-PLUS offered on a TLS link that gives no end-point hash or
on a link that is not TLS, and a hook that returns `false` or throws are refusals: `down(handshake_refused)`, never
retried, `error()` holding the reason. Any other startup failure (57P03, the server is starting; 53300, too many
connections), a link lost during the handshake or a handshake past the attempt's deadline is one more attempt, and every
attempt ends with an error of its own: the server's error that ended it -- a startup the server failed, a FATAL of the
handshake (the backend exits after it: the attempt is over whatever the hook then says, and a FATAL read with the
startup's ReadyForQuery ends it before any hook runs), a LISTEN replay it failed -- stays in `error()`, the message and
the SQLSTATE, never the loss of the link that follows (a 53300 sent after AuthenticationOk used to read `database
disconnected`); a link the peer closed before any answer, or bytes the protocol refused, reads `database disconnected`;
what the client's answer to an authentication request threw is named; an authentication request once the startup is
settled ends the link (`protocol`), `error()` reading the loss; an ERROR the handshake went on after (a hook's query
whose failure it tolerated) ended nothing, and a link lost later reads as the loss; a `disconnect()` before
AuthenticationOk reads `database disconnected by client`, as after it. A run that spends its policy ends
`down(retries_exhausted)`, `error()` reading `reconnection attempts exhausted -- the last attempt: ` and that attempt's
error, ` (SQLSTATE <code>)` when the server sent it -- the words alone for `connect_with_retry()` of zero attempts,
which makes none; an ARMED run of zero attempts, after a ready link's loss, reads `reconnection attempts exhausted --
the policy allows none; the session ended with: ` and why it ended.

**A run recovers a lost ready connection, and only that.** `enable_auto_reconnect(policy)` arms it; the policy is
`qb::pg::RetryPolicy`, which is qb-io's `qb::io::reconnect_policy` (attempts, exponential jittered backoff, a per-attempt
`connect_timeout`, an `on_retry` hook). `connect_with_retry(policy)` makes the same attempts up front. A run that
waits between two attempts is let go by what supersedes it -- a `disconnect()`, the connection's destruction --:
`connect_with_retry()` answers `false` at the caller's next loop pass, not when its back-off is over (Huly QB-1283).
So is an attempt whose transport is still being made (TCP, the SSLRequest, the TLS handshake): the awaiting `connect()`
answers `false` at the next pass, not when the connector reports. A run whose awaiting coroutine is DESTROYED while it
runs leaves the connection as it was -- `connecting`, or `handshaking` during its handshake: its hook goes with it, its
link stays until its deadline --: every `connect()` answers `false` at once until a `disconnect()`, which whoever
destroyed that coroutine must call. An explicit `disconnect()` is terminal whatever the policy, and ends the session.
Ending a ready session or a handshake, it leaves `error()` reading `database disconnected by client` -- from a
completion callback as outside one, whatever error that callback was handed or an earlier query left; the callback's own
argument is a value of its own, never `error()` itself, and keeps what it said --, unless the server's error had already
ended the session (a FATAL read, a LISTEN replay it failed): that error stays, the server having ended the session
first. That holds once its teardown and its drain are over, whatever a failure callback of the drained work wrote
meanwhile -- a query it submits again is refused on the handle now down, a fluent `.then()` that disconnects and then
throws has its exception written up to the connection: `error()` and `on_disconnected` read the client's end (or the
server's FATAL) all the same. With no session to end -- the connection idle or already `down` -- `error()` keeps what
it holds, the refusal of a statement submitted there included, whose error callback may call `disconnect()`; between
two attempts `disconnect()` ends the run, and `error()` reads the last attempt's error, whatever a statement refused
meanwhile wrote; an attempt ended while its transport is still being made (TCP, and for a secure database
the SSLRequest and the TLS handshake), which holds no error of its own yet -- `error()` reading nothing, or what an
earlier `connect()` left there: a `connect()` does not reset it --, reads `database disconnected by client` too (Huly
QB-1283). `disconnect()` names its cause before it fails anything: a link the peer closes under one of its failure
callbacks is still the client's end (`user`, no reconnection run). A lost link has the same last word once its own drain
is over: `error()`, `on_disconnected` and `on_down` read the loss -- the server's FATAL that had ended the session, else
`database disconnected` --, whatever a failure callback of the drained work wrote meanwhile; not once an attempt has
ended since -- of a `connect()` such a callback began, of the reconnection run --, whose error `error()` then reads
(Huly QB-1283). The rule behind both: `error()` is written by the connection's own events -- a query's failure the
server or the client reported, a loss, a `disconnect()`, an attempt's end, a run's end --, and of what a callback does
only its `connect()` and `disconnect()` count; what its own pushes or throws wrote is undone at a session's end --
before each callback of the drain, a drained query's or a fluent node's (a fluent `.error()` chained on the connection
is handed `error()`; one chained inside a block, the block's last error -- the drain's, which the node the drain
fails carries, unless a callback of that block wrote over it since), when the
drain is over, before a hook is told and when it has returned (a hook is such a callback; one that destroyed the
connection leaves nothing to put back), and where the connection reads `error()` to decide: its link's teardown, a
`disconnect()` that ends an attempt, the end of a run --, and a teardown that runs after a `connect()` began writes
nothing, whatever ended the old link. An `await()` -- on the connection or through a block -- reports in its `status`
the failures of its own window (Huly QB-1283): the first failure written on the awaiting node while it waits -- a
statement's ERROR (recorded before its callback runs, on the statement and on every node it fails, up to the connection
or to the first savepoint, which may recover it; a node below the connection keeps it in its `error()`), the error of a
callback that threw, a session's end (the loss, a FATAL, the client's end, recorded as the connection says it, before
any callback of the user runs, in every `await()` open on the connection, a block's too), a refusal -- is recorded at
that moment, the cause (3.3.0 reported the last one written), and nothing written later in the same loop turn (a
callback's refused push, a new attempt's install, the next session's start, a nested `await()`) replaces it or turns it
into a success; with nothing recorded, a failure found at entry that no `await()` reported yet -- nothing queued then, or written by the program's own call the `await()` is chained on --,
its text the connection's word at that time -- or, when that word holds no cause (a throw leaves the connection none),
the first cause that reached the connection since its result was last made true, which that `await()` reports once and
every later failure replaces -- the root's kept cause lives exactly as long as the false result it explains: it is
cleared where the root's result is made true, and nowhere else (`prepare_reconnect()` makes it true: a new attempt owes
nothing of the old session, whose statements were each told their outcome; so does a session's `ready`; a reconnection
run's new link resets `error()` and keeps the result, and the cause with it: the loss it follows is still owed to an
`await()`, in its own words)
(a failure found at entry and written in the loop -- an earlier statement's ERROR, a session's end -- with work queued
at entry is that work's await()'s to leave: the await() reports its own work, never an earlier operation's, and resets
`error()` at its exit, as 3.3.0 did -- the statement it failed reports it when it goes: an `await()` opened between a
statement's ERROR and its ReadyForQuery reports that ERROR; one written by the program's own call outside the loop's
run -- a statement refused at its turn inside `execute()`, before anything of it left -- is reported by the `await()` chained on that call whatever is queued at entry: 3.3.0 reported success
when that statement's callback had queued more work; another call of the program before that `await()`
(`execute(a).execute(b).await()` is two calls), a turn of the loop, or another run of the program's code on a core (the
next event handler or tick callback, whichever actor's) makes it an earlier operation's, and one written
while the loop runs -- by a coroutine, a timer, a deferred call, a callback -- is told to its own caller only, as 3.3.0
did); else success -- never a success for a failure recorded on the awaiting node (a
statement a savepoint recovered is none). The record is per node: an `await()` reports its node's outcome, and never
changes the state of a node below the connection's root -- a block's result is its accumulated outcome, which its COMMIT
or ROLLBACK, its fluent `.then()` / `.error()` and the queue read: a block that failed (its callback threw, a statement
failed, a `.then()` chained in it threw) is rolled back, awaited or not. What it waits on may be destroyed while it
waits -- the connection by a hook allowed to destroy it, a block's node by its own completion when the block is awaited
outside its callbacks --: it then returns at once and reads nothing of it again, false with `the connection was
destroyed while this await() waited`, or the block's outcome: the first failure of its subtree -- the failing
statement's error, however deep, recorded on every node it fails --, else success: its statements' outcome, not its
COMMIT's, which an `await()` on the connection reports (a ROLLBACK with the block's cause); and no rows (they are its
callbacks'). Such a block's `await()` returns when the block's node completes, its COMMIT or ROLLBACK still queued; an
`await()` on the connection waits for those too (`db.begin(...).then()`). The block reference -- the `Transaction &` its
callback is handed -- is valid until the block completes: using or awaiting it after is a dangling reference -- a block
or a savepoint that has failed (a statement of it, a callback of it that threw, a `.then()` chained in it that threw)
stays valid until its ROLLBACK / ROLLBACK TO is answered. Every statement has ONE outcome: a block, a savepoint or a
statement's callback whose result has gone false -- its callback threw, a statement it queued failed, a `.then()`
chained on it threw: one rule for one event -- sends nothing more it queued, and each statement queued on it -- one its
callback queued before it threw, one a failing statement's error callback queued, one queued after a failing one -- is
told, a client error naming the block's failure (`not sent: the block it was queued in had failed -- ...`); a statement
queued under a statement's callback after one that failed is told the same (`not sent: the statement it was queued under
had failed -- ...`); a coroutine awaiting one is resumed with it. Each is a completed query: `on_query_complete` is told
and `stats()` counts it. What is queued on a failed block while it is kept is told when its ROLLBACK is answered, a
second text (`not sent: the block it was queued in has ended, rolled back -- ...`; on a kept SAVEPOINT, whose ROLLBACK
TO the block goes on after, `not sent: the savepoint it was queued in was rolled back -- ...`): after it the handle is
gone. A
statement that must run after a failure is queued on the CONNECTION (`db.execute(...)` from the error callback), never
on the failed block's or the failed statement's handle; it runs after the block's ROLLBACK. A callback told "not sent"
that queues again on the same failed handle is told again at once, for as long as it does (the module logs one warning
past 1000 times). A database destroyed while a failed block is kept runs none of its callbacks, nor resumes a coroutine
awaiting a statement queued on it. A session that ends while a failed block's ROLLBACK is in flight tells what was
queued on that block the connection's word, as every other statement of that drain. A savepoint's `await()` likewise
reports its own outcome: rolled back to -- its callback threw, a statement in it failed --, it reports why, and a fluent
`.error()` chained in it runs and a `.then()` does not, though the enclosing block goes on and may commit; its error
callback that throws is contained: the enclosing block is rolled back, the throw its cause, and the link goes on. A
COMMIT, END or PREPARE TRANSACTION that PostgreSQL answers with ROLLBACK -- the transaction had failed -- is a FAILURE,
SQLSTATE 25P02: the statement the query begins with, read past blanks, empty statements and comments (`co_await
db.commit()`, `execute("COMMIT")` or `END`, a prepared COMMIT or END executed by name -- its SQL read from the statement
cache --, a block's own COMMIT, a query stream's shared block); a string of several statements reports that first
statement's answer -- what follows it in the string ran after it, a later ROLLBACK, ROLLBACK TO or ABORT included. An
inline `query("COMMIT", args...)` commits a good transaction; in a failed one PostgreSQL refuses it at Bind with its own
25P02, which does NOT end the transaction: the block is still open and failed. The transaction status is known at the
answer for a statement that RAN and is its string's first: BEGIN and START TRANSACTION start the block, the statement
that ends it ends it (`in_transaction()`), and an ERROR inside a block fails it (`in_failed_transaction()`). An ERROR
that answers a statement which would end the block (COMMIT, END, ROLLBACK, ABORT, PREPARE TRANSACTION) is not guessed:
one that ran ended the block, rolled back (a deferred constraint at COMMIT: `E:23503 | Z:I`), one that did not run left
it open and failed (a syntax error in the COMMIT text: `E:42601 | Z:E`, PostgreSQL 18.7) -- the status stays as it was
until the ReadyForQuery says which, and `last_transaction_failed()` is set there when the block ended; a later statement
of a string is read at the ReadyForQuery too (an `INSERT ...; COMMIT` whose COMMIT fails reads failed and open until
`Z:I`). `with_transaction` -- and a `query_stream`'s own block -- acts on ITS block, on the server's word. Its BEGIN
arms a record of the block it opens (a BEGIN that finds a block open is refused, "connection already in a transaction
block", and the body never runs); every decision after it is taken once each statement queued before has had its
ReadyForQuery, on that record -- never on `in_transaction()` when the coroutine happens to run: a COMMIT that ran and
failed leaves the session idle, and another unit of work may have begun a block of its own by then. When the body
returns: the block open and sound, COMMIT; open and failed, ROLLBACK and 25P02; ended by the body with a COMMIT, a
ROLLBACK or a PREPARE TRANSACTION the server accepted, nothing is sent and the body's value is the success -- "success"
means the body returned and its block did not end against it --; ended against the statement meant to end it (an ERROR,
a COMMIT answered ROLLBACK), the failure with the server's error, nothing sent; ended by the end of the session, the
failure. Its own COMMIT failed: the status of that COMMIT's ReadyForQuery decides -- `E`, the block left open and
failed, ROLLBACK; `I`, the server ended the block, nothing is sent. Its waits are the connection's, ended as every
statement's wait is: by the answer, by the link's loss, or by the caller's own deadline (`with_deadline()`), which
destroys the wrapper. A wrapper whose frame is destroyed leaves its block to the rule of an abandoned block
([transaction.md](./transaction.md#one-connection-one-block), rule 3). A server that holds a
ReadyForQuery holds
the wrapper as it holds any statement; once the answer comes, the connection ends the block by that rule and the next
`with_transaction` runs (Huly QB-1283). On the connection it then leaves `error()` and the result: made from the
connection's own drain, or from one of its hooks or callbacks while it is not `ready` (a session that ended, or one not
begun yet), as it found them; if a session -- a live link, from AuthenticationOk, lost or ended by the client -- ended
while it waited, `error()` is the connection's word at return (the loss, the FATAL, the client's end -- or, once a new
attempt's link is installed, that attempt's: nothing yet, `unknown error`); if a session began while it waited,
`error()` as the connection left it, neutral at `ready`; made while the connection is not `ready`, `error()` and the
word kept beside it as found -- the connection's last word, which `disconnect()` and every "once down" reading read;
otherwise both reset, as 3.3.0 did. Outside the first case the result is reset: a failure is reported once -- the
`status`, what failed in its window or was found unreported with nothing queued; `error()`, the connection's last word;
a word put back (`disconnect()` between two attempts) keeps its reported mark. Under a completion callback of the
connection, or a handler of its read dispatch (`on_notify`, `on_notice`), where nothing of the connection is sent or
read until the handler returns, an `await()` that finds work queued could never return: it is refused at once, its
`status` saying why, and cancels nothing -- the work stays queued and runs (under a read-dispatch handler it was already
sent): do not submit it again. On the connection during a handshake, an `await()` waits for the handshake's own
statements (the LISTEN replay, the hook's) and reports them. A session begins at `ready`, with the result true and
`error()` neutral, whatever its handshake failed; the link's install sets no result, as in 3.3.0, so an `await()` with
nothing queued made during a later handshake reports the earlier drain's failure if no `await()` reported it. On a live
session what a fluent callback threw stays: it is that block's failure. The hooks report the transitions once each:

```cpp
db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_initial_delay(100ms).with_max_delay(5s));
db.on_connected([] { /* ready: the first connection, and after every reconnection */ });
db.on_disconnected([](qb::io::down_reason why) { /* a ready connection was lost: user, peer or protocol */ });
db.on_down([](qb::io::down_reason why) { /* terminal */ });
```

`on_disconnected` fires after the work in flight failed and before the reconnection decision — `state()` reads
`reconnecting` or `down` as the policy stands, and a hook that disarms the policy prevents the run; it strictly
alternates with `on_connected`. What was in flight when a ready link dropped fails once — with the server's reason, or
`database disconnected` — and is never replayed: re-issue it after `on_connected`. `error()` reads the loss,
`database disconnected`, unless the server ended the session with a FATAL (57P01 at a shutdown or a
`pg_terminate_backend()`, 57P05 at `idle_session_timeout`, 25P03 at `idle_in_transaction_session_timeout`): then it
keeps that FATAL, its SQLSTATE and its fields, in `on_disconnected` and once `down` (Huly QB-1283), whatever reset
`error()` in between (a root `await()`: its status then holds the FATAL, the query it sent failing with `database
disconnected`) -- an ERROR the session went on after ends nothing. `stats().reconnects` counts the ready connections reached after a lost one.

An error callback of that work, like the hook, may itself call `disconnect()` or `connect()`: it owns the connection
from then on, and the loss decides nothing after it (since 3.4 for the error callbacks, Huly QB-1278); the `connect()`
is begun there, never awaited to its end -- see "A link is installed only once..." above. A `disconnect()`
made there starts no run, whatever the policy: armed when the link was lost, the connection is `down` with
`down_reason::user` at once; armed by that same callback, it stays `down` as the loss left it. A `connect()` made there
(accepted when no policy is armed: the connection reads `down`; refused while it reads `reconnecting`) is not undone
-- the loss never settles `down`, so `on_down` does not fire for it.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6884-6888 (_epoch read before any callback runs) -->
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6960-6962 (_epoch compared after the hook) -->

**LISTEN survives a reconnection.** `listen()`, `unlisten()` and `unlisten_all()` maintain the connection's listened
set (`listened_channels()`) when the server confirms them, and every new session replays it before any other query. A
`LISTEN` written as SQL is not tracked (the connection says so once, at DEBUG). PostgreSQL does not replay the NOTIFYs a
session missed, so the consumers say where the stream has a hole — see [transaction.md](./transaction.md#listen--notify).

### Fail-all-on-disconnect

A connection is a **single serial stream**: queries queue behind one another. When the link drops, the disconnect
handler does more than fail the one in-flight query — it calls `fail_all_pending(...)` on the root transaction, which
drains **every** queued query and pending sub-transaction so their callers' awaiters resume with the error instead of
hanging forever. `fail_all_pending` swaps the queues out before draining (tells the work where it stands, where memory
for that is refused), so an error callback that enqueues new work does not re-enter the traversal. The connection
drains through `fail_all_pending_counted`, which hands the traversal a `drained_query_observer`: every drained query is
counted in `stats()` and reported to an `on_query_complete` hook before its own error callback runs (Huly QB-115).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:6834-6975,6938 (in that order: the on disconnected handler; the fail_all_pending_counted call); qbm/pgsql/src/qbm/pgsql/transaction.h:759; qbm/pgsql/src/qbm/pgsql/transaction.cpp:362-374,415-463 -->

This also covers a malformed wire message and an unsupported/hostile auth method: both mark the protocol invalid (
`not_ok()`), which disposes the I/O layer and fires `event::disconnected`, whose handler fails pending work; during a
handshake the attempt fails (`down_reason::protocol` for a plain `connect()`, one more attempt for a run).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h:360-389 (onMessage noexcept containment -> not_ok) -->

### Destruction, and a database kept in static storage

Destroying a `database` is not a `disconnect()`: the queries in flight and queued are discarded with it and none of
their callbacks runs -- call `disconnect()` first when they must hear. The destructor marks the connection gone for the
coroutines of the engine that are still suspended, settles the wait of a handshake, and lets the TCP client close the
socket: the server reads a clean end of stream -- a reset only when the database goes with bytes of the server still
unread, as any TCP close gives.

A coroutine that waits on the server when its connection is destroyed, the session live, is **never resumed**, as in
3.3.0: one that awaits a statement, in flight or queued; a unit of work (`with_transaction`) at its `BEGIN`, at a
statement of its body or at its `COMMIT`; a stream (`query_stream`) at its `BEGIN` or at a `FETCH`, alone in its block
or joined to another's. It is told nothing, its frame stays parked, and what owns the frame destroys it -- the
scheduler, for a spawned coroutine, when it is recycled or destroyed. A caller that destroys a connection to stop a unit
and awaits that unit's answer waits for ever: `disconnect()` first, which fails every statement in flight or queued and
resumes the coroutine that awaits it. Resumed after the destruction is only a frame that something had handed to the
scheduler BEFORE it -- an answer, or the session's end: the link lost, a `disconnect()` --, the connection destroyed
before the frame's turn: a unit or a stream then reads nothing of the connection and is told `connection is not
established; query rejected (the handle is disconnected)`, or, the end of its block in flight when the session ended,
that its outcome is unknown (SQLSTATE 08007), or, that end answered before the destruction, its answer -- rule 3 of
[One connection, one block](./transaction.md#one-connection-one-block). Two waits ARE ended by the destruction: a
`connect()` in progress answers `false`, and a co-consumer's `receive()` answers `nullopt`.

It asks nothing of the event loop, and that is what makes a `static` database safe. `exit()` -- and the return from
`main` -- destroys the main thread's thread-locals before the objects with static storage, and the loop of qb-io is a
thread-local: such a database is destroyed after the loop it ran on, where a request for the loop stops the process on
a line that names it. Never connected, in its handshake, ready, with a query in flight, disconnected or in a
reconnection run, with a policy armed or without, it ends with nothing printed; a coroutine parked on one of its
queries was destroyed with the loop, before it, and is not resumed (Huly QB-1246).
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (Database::~Database) -->

---

### Allocation limits (Huly QB-1284)

The module prepares the shared success error, allocation error and empty result when the image loads. If it cannot
make those objects, the process stops before they can be used. In a checked build the standard library can also stop while
allocating bookkeeping for a non-throwing container move. Any other allocation the connection is refused is told: thrown to
the caller, given to the statement it was for, or the connection ends and each statement waiting is told the loss.

While a connection is being made, a refused allocation is an attempt that failed: `error()` names the memory, the
policy's next attempt follows, and with none left the connection is `down` and `on_down` says so -- `connect()`,
`connect_with_retry()` and an adoption answer `false`, a reconnection run ends `retries_exhausted`. Refused between two
attempts, it ends the run. Refused before the first attempt begins, the call throws `std::bad_alloc` and the connection
is as it was. It is never read as a refusal of the server or of the connection string.
<!-- src: qbm/pgsql/src/qbm/pgsql/pgsql.h (Database::attempt_threw_) -->

A unit or the last stream abandoned with its block open queues a rollback, which asks for memory. Refused it, the
connection ends, and the server rolls the block back with it: what is queued is told the loss, and a reconnection policy
applies.
The cancellation timer for an unfinished handshake hook is part of the hook's state.

## Pitfalls

- **No blocking `connect()`.** `connect()` returns an awaiter; nothing happens until you `co_await` it or pass it to
  `run_sync`. A discarded `db.connect(...)` does **not** connect.
- **Scheme does not pick TLS.** Security is the alias (`tcp::database` vs `tcp::ssl::database`), a compile-time choice.
  The `tcp` / `ssl` / `socket` scheme in the string only feeds host resolution.
- **TLS does not verify by default.** `ssl_verify` is `ssl_verify_mode::none`. For untrusted networks, set it to
  `ssl_verify_mode::full` (via the `connect(connection_options)` overload) before connecting. Encryption without
  verification does not protect against an active man-in-the-middle.
- **Database name uses square brackets.** `…:5432[mydb]`, not `…/mydb`. This is the module's parser convention.
- **Reuse after `disconnect()` works directly.** A subsequent `connect()` on the *same* object starts a new handshake
  and a new session: prepared statements do not survive it. `prepare_reconnect()` only closes the old fd earlier.
- **Nothing runs on a connection that is not ready.** Work submitted while it connects, handshakes or reconnects is
  refused, once, with `connection is not established` — it is not held for later (qbm-redis holds it). Wait for
  `connect()` or `on_connected`; inside the handshake, use the `handshake_session`.
- **`is_connection_alive()` is local-only.** It reads `SO_ERROR`, not the wire. Use keepalive or treat a query failure
  as the real liveness signal.
- **Connect-time timeout vs statement timeout are different.** `connect(qb::duration)` and `connect_timeout` bound one
  *attempt*, from its beginning to ready. `Transaction::set_timeout(qb::duration)` sets PostgreSQL `statement_timeout` for each later `begin()` until changed —
  see [transaction.md](./transaction.md). Do not conflate them.
- **Time types.** Connection deadlines are `qb::duration`. The retired tokens `qb::Timestamp`, `qb::Duration`,
  `qb::TimePoint`, `to_timestamp(`, and `to_time_point(` must not appear in your code — they no longer exist in this
  API. (PostgreSQL `timestamptz` values map to `qb::wall_time` on the result side; see [types.md](./types.md).)

---

## See also

- [actors.md](./actors.md) — the client inside a `qb::Actor`: `onInit()`, `spawn`, cancellation, shutdown order
- [transaction.md](./transaction.md) — the client *is* the root transaction; `set_timeout` vs connect timeout
- [queries.md](./queries.md) — `execute` / `prepare`, and the LISTEN/NOTIFY consumers
- [error_handling.md](./error_handling.md) — connection and query error types
- [testing.md](./testing.md) — `QB_PG_DSN` / `QB_PG_SSL_DSN` environment variables for the test suite
- [README.md](../README.md) — install, `qb_load_modules`, linking `qbm::pgsql`
