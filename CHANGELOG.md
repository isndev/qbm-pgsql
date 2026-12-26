# Changelog

All notable changes to the qbm-pgsql module are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the module tracks the qb framework's
[Semantic Versioning](https://semver.org/). Framework-wide policy is in the qb
[VERSIONING](https://github.com/isndev/qb/blob/main/VERSIONING.md) document.

## [Unreleased]

### Added

- **`Reply<T>::error()` on an rvalue gives the error away, as `result()` does the value (Huly QB-1284).**
  `std::move(reply).error()` moves out an `error::db_error`. Its strings move and its server fields stay shared.
  libstdc++ and libc++ share the exception text. MSVC may copy it with `malloc` even on a move. A failed copy
  can leave a client error saying `Unknown exception`. A server message still comes from the shared fields.
  `auto const &e = (co_await db.execute(sql)).error();` now keeps the error alive.
  `reply.error()` is the `const &` it was. `&Reply<T>::error` names two functions now: name the type of the pointer.
- **`connection_options::channel_binding` and `require_auth`, on libpq's model (Huly QB-1283).** `channel_binding` is an
  enumeration, `channel_binding_mode`, as `ssl_verify` is `ssl_verify_mode`: `disable` never binds (SCRAM-SHA-256, gs2
  `n,,`) -- the way to a server whose TLS certificate gives no end-point hash (an Ed25519 certificate), which 3.4's
  refusal of SCRAM-SHA-256-PLUS there left with none --; `prefer`, the default in every build, the behaviour unchanged
  (in a build without TLS it binds nothing, as libpq's `disable`, its default there); `require` refuses the session
  unless SCRAM-SHA-256-PLUS completes with a binding: a cleartext or MD5 password request, SCRAM without -PLUS, an
  AuthenticationOk with no SASL exchange are refused before they are answered, on a link that is not TLS connect() is
  refused before anything is sent (this client's choice: libpq's documentation does not say when it fails there), and in
  a build without TLS it is refused naming the build. `require_auth`, a string in libpq's syntax: the methods the client
  accepts, libpq's names (`password`, `md5`, `scram-sha-256`, `gss`, `sspi`, `oauth`, `none`, or their `!` negations;
  empty, the default, accepts any): a request outside it is refused before the client answers it -- a SASL request is
  the method of the mechanism the client would run, SCRAM when offered, else OAUTHBEARER; a method the list allows and
  this client does not implement (gss, sspi, oauth) is refused all the same -- until now nothing let a client forbid a
  cleartext or MD5 password request. Both are APPENDED at the end of `connection_options`, after `keepalive_*`: no field
  of 3.3.0 moves, and a positional aggregate initialisation of 3.3.0's fields compiles as it did; a structured binding
  names every field, so `auto const &[alias, ..., keepalive_idle] = options;`, written for 3.3.0's fourteen, no longer
  compiles until it names `channel_binding` and `require_auth` after them. The connection string
  carries them, libpq's way: `...[database]?channel_binding=require&require_auth=scram-sha-256` (and `ssl_verify=none` or
  `full`), read by `connection_options::parse()` -- an unknown parameter, a value that is not one, a parameter given
  twice or any other text after the database is a refusal at parse that names it. Each connect form's argument defines
  the options of THAT connection, a conninfo string's model: a string form after `connect(options)` does not keep the
  earlier options; `connect(connection_options, raw_io)` and `connect_with_retry(connection_options, policy)` give an
  adoption and a run their options without a DSN. Validated again at connect(), per attempt (a value cast into the
  enumeration, an unknown method, a mixed or repeated list: a refusal that names it; spaces around the commas ignored:
  this client's leniency, libpq's documentation does not say); a refusal is the handshake's (`down(handshake_refused)`,
  never retried), its text naming the option, its value and what the server asked. Cases: every cell of {disable,
  prefer, require} x {SCRAM-SHA-256-PLUS and SCRAM-SHA-256, SCRAM-SHA-256 alone, -PLUS alone, a cleartext password, MD5,
  trust} x {TLS with an end-point hash, TLS without one, a cleartext link} on the fake backend, what it answered or that
  it answered nothing; require_auth lists and negations against each request, `oauth` each way, an AuthenticationOk after
  an unfinished SCRAM exchange refused; the invalid values; the default and `require` in a build without TLS (the
  SSL-off tree); the parameters of a connection string and its refusals, and 3.3.0's positional initialisation
  (`tests/unit/dsn/dsn-parse.cpp`); every connect form on one database; live, what the local PostgreSQL 18 allows.

- **A `Database` kept in static storage is witnessed through process exit, and what it does there is written down
  (Huly QB-1246).** `exit()` destroys the main thread's event loop, a thread-local, before the objects with static
  storage, so a `static` database is destroyed after the loop it ran on, where a request for the loop stops the
  process on qb-io's named line. `~Database` asks nothing of it, and `qbm-pgsql-test-system-client-static-exit` now
  holds that: a database with static storage runs to the end of a child process -- never connected, in its handshake,
  ready, a query in flight and one queued with their callbacks pending, a coroutine parked on a query, disconnected,
  a reconnection run waiting for its next attempt, the handshake of a run in flight, with a reconnection policy armed
  and without -- ended from `main`, from a callback of the loop, from a result's callback and from a coroutine. Each
  child must print its judge's line and nothing else; the judge, an `atexit` handler registered before the database,
  asserts that it was destroyed after the loop, reads the end of the peer's stream (a clean EOF, never a reset) and
  asks LeakSanitizer. The 26 cases pass on the code as it was: no product line changes. The peer is a scripted
  backend, so the binary needs no daemon; `qbm-pgsql-test-integration-client-static-exit` is the same source with the
  relay in front of the live PostgreSQL, registered where the build has OpenSSL (without it the module answers
  neither MD5 nor SCRAM) and skipped, not failed, only where the network refuses the connection to the daemon -- a
  daemon that answers and a connect that fails anyway is a failure. The contract is stated where it lives -- a database
  destroyed is not
  disconnected: the queries in flight and queued are discarded with it and none of their callbacks runs -- in
  `readme/connection.md` and the `llm/` reference.

- **A prepared statement whose cached plan went stale is re-prepared, and the execution whose Bind it refused retried
  once outside a transaction block (Huly QB-114).** A DDL that changes a statement's result columns -- an `ALTER TABLE`
  that adds a column under a `SELECT *`, a column widened from `int` to `bigint` -- makes PostgreSQL refuse every later
  Bind of it with SQLSTATE 0A000 (`cached plan must not change result type`, routine `RevalidateCachedQuery`); the
  error repeated on every execution, and preparing the name again failed with 42P05 while the server still held it, so
  the only recoveries were a `DEALLOCATE` in SQL or a new connection (measured on PostgreSQL 18.6). The client now marks
  the statement stale and re-prepares it -- `Close('S')`, `Parse`, `Describe('S')`, `Sync`, one round trip -- before it
  binds it again, the Bind taking its result formats from the NEW columns. Outside a block the execution whose Bind was
  refused is retried once, transparently: the server refused it at Bind, before executing it, and the implicit
  transaction it ran in ended with the error. In a block the error is the caller's (the block is aborted; a retry could
  only fail with 25P02), and the statement's first execution once the block is live again -- after the `ROLLBACK`, or
  a `ROLLBACK TO SAVEPOINT` -- re-prepares it first; one sent while the block is still failed is bound as it is and gets
  the server's 25P02, re-preparing nothing. Only a refused Bind is the statement's stale plan: the server sends
  BindComplete once that plan is valid, so a 0A000 after it was raised by the execution -- a function that `EXECUTE`s
  a SQL-level prepared statement whose table changed, with or without rows before it. That error is the caller's, and
  the execution is not replayed (it may have done what a rollback does not undo -- a sequence's `nextval` -- and a
  replay would deliver its rows twice), nor its statement marked or re-prepared. The routine field alone identifies the
  case: the message is localized, and 0A000 is any feature the server does not support. A re-preparation that fails
  fails the execution with its own error, and the statement stays marked; the unnamed statement of an inline
  `query(sql, args...)` is parsed on every call and is not concerned. `stats().prepared_replans` counts the
  re-preparations (`qb_pgsql_prepared_replans_total` in `<qbm/pgsql/metrics.h>`); the retried execution is one query,
  counted and reported once. Proven live on PostgreSQL 18.6 (three cases, each failing without the change, and a
  function whose inner `EXECUTE` raises the 0A000 after BindComplete: one `nextval`, no re-preparation), against a
  scripted backend (twelve wire cases, among them commands queued behind the refused execution, a block made live
  again by a `ROLLBACK TO SAVEPOINT`, and a 0A000 after BindComplete with and without rows) and in six unit cases of
  the marks' bookkeeping; every mutant tried -- eight of the logic, then sixteen of the logic and the bookkeeping, then
  nine of the BindComplete and failed-block guards and of the moved-from storage -- was caught. ABI: `PreparedStorage`
  gains the stale marks and an out-of-line move constructor that leaves the source empty, `Database` the
  re-preparation state, `qb::pg::stats` the `prepared_replans` field, last (a positional
  initializer of 3.3.0's twelve members gives each what it gave; a structured binding names every member, so
  `auto [queries, ..., last_query_duration] = db.stats();`, written for those twelve, no longer compiles until it
  names `prepared_replans` after them) and the internal `ISqlQuery` the virtual
  `prepared_statement()` -- additive growth in qbm classes; consumers recompile with the train.

### Changed

- **A text read from a message is copied once with GCC 13 too (Huly QB-1284).** Each text of a message -- an error's fields,
  a notice's, a command's tag, a column in text format -- was assigned from the buffer's iterators. libstdc++ before 14
  makes a second string of them and copies it: two allocations and two copies for each text past 15 octets, in 3.3.0 too.
  It is assigned by address: one of each with every library.
- **A statement takes the buffers its parameters were written in.** `QueryParams` copied both -- the bytes and the types --
  out of a serializer it then destroyed: two allocations and two copies less for every statement with parameters.
  `ParamSerializer::params_buffer()` and `param_types()` give theirs up on an rvalue, and lend them as before otherwise.
  g++ 13's `-Wstringop-overread` on that copy is gone, and with it the `#pragma` that hid g++ 14's `-Warray-bounds`.
- **Move exception specifications reflect the stored types (Huly QB-1284).** The move constructor of
  `detail::PreparedStorage` can throw if construction of its empty list fails. Its move assignment stays `noexcept`.
  The move constructor and move assignment of `detail::pg_awaiter<T, Operation>` follow `Operation`. The statement
  awaiters that hold `std::function` still move without throwing.

- **`error::db_error::what()` now overrides `std::runtime_error::what()` (Huly QB-1284).** For a server error
  it reads the message in the shared server fields. Copies keep that message even when copying the exception
  text fails. Client errors still use the base exception's text and the exception specification is unchanged.

- **`Reply::_err` holds an error only where there is one (Huly QB-1284).** The member a program could read beside
  `error()` is a `std::optional<error::db_error>`: `r._err.code` no longer compiles. `r.error().code` reads what it did.
- **A callable given by name is copied (Huly QB-1284).** `begin`, `savepoint`, `execute`, `prepare`, `then`, `success`,
  `error`, `execute_file`, `prepare_file`, `notify`, `listen`, `unlisten`, `unlisten_all` and `with_transaction` copy a
  callable given by name, as `std::thread` and `std::bind` do, and move in one given as a temporary or by `std::move`
  -- as the statements of 3.3.0 do, where `with_transaction` keeps a reference to that one too. The copy has the type
  the name has, const included, and is made by the call, which throws what the copy throws and queues nothing. A 3.3.0
  program can see two things change. A callable with state of its own -- a hand-written functor, a `mutable` lambda
  given twice -- no longer shares that state with the caller's object: `std::ref(cb)` shares it, and the object must
  then live until the last call. A callable whose type declares a copy it cannot make -- a closure that holds a
  `std::vector<std::unique_ptr<T>>` -- no longer compiles when given by name: give it by `std::move(cb)` or
  `std::ref(cb)`. Kept by reference, as in 3.3.0: a named callable whose type cannot be built from the name -- no
  usable copy; a function --, or is a polymorphic class that is not final (a copy could slice it) -- keep it alive
  until its last call, or move it in. `with_transaction` also keeps by reference, by name or as a temporary, a body its
  coroutine frame cannot take by value (a copy or a move that is `explicit` or deleted, a const object that only moves,
  a type that copies and does not move), a body moved in whose class is polymorphic and not final, and one aligned past
  a cache line: such a body, and whatever it reads, lives until the unit has ended -- await the unit in its own
  expression, or keep the body alive. A statement destroys its copy with its node, whose destructor is `noexcept`: a
  copy whose own destructor throws there ends the program. The success callable of `listen`, `unlisten` and
  `unlisten_all`, which 3.3.0 already copied, is untouched: copied as the type named, whatever that type.
- **A file form and a notification report the file or the channel, nothing else (Huly QB-1284).** `execute_file`,
  `prepare_file`, `notify`, `listen` and `unlisten` call their error callback, and throw their own error, for a file
  that cannot be read or a channel that is refused. What the statement throws as it is queued -- a callable's copy or
  move that throws -- propagates as it is, and no callback is called for it; the file forms of 3.3.0 report it as
  `Error reading SQL file` and call the error callback.
- **PostgreSQL reads group small fragments (Huly QB-1283).** The client decodes the length once, checks the
  connection's limit as soon as the header arrives and waits for 256 bytes or the complete frame, whichever comes
  first. It copies that prefix and appends only new bytes up to the end of the frame. A handler can retain the
  message after the next read. A reset, a rejected frame or a disconnected session releases the partial copy.
  A contiguous string or vector also works as the input buffer. Every tag byte keeps its unsigned value and the
  client treats an unassigned tag as an unknown message.

- **Rebuild users of the PostgreSQL client (Huly QB-1283).** With TLS and logging enabled in x86-64 Release
  builds, `sizeof(qb::pg::connection_options)` grew from 320 to 352 bytes since 3.3.0 on both platforms measured.
  `sizeof(qb::pg::tcp::database)` grew from 2328 to 2888 bytes on Linux (GCC 14) and from 2488 to 3064 bytes on
  Windows (MSVC). These sizes depend on the toolchain and build configuration.

- **`with_transaction`'s refusal at its entry has words true wherever it is given (Huly QB-1283).** Its `client_error`
  reads `with_transaction: a transaction block is open, being begun or being rolled back on this connection; units do
  not nest (a SAVEPOINT inside a unit); after a deadline, retry once the abandoned block has ended -- with the session,
  should the server refuse its ROLLBACK`. 3.3.0 gave `with_transaction: connection already in a transaction block;
  nested transactions are not supported (...) — use a SAVEPOINT instead`, only while `in_transaction()` read true; it is
  now given also while a unit's or the streams' BEGIN is queued (Fixed), and a retry right after the caller's own unit
  was destroyed meets it with nothing nested. Same type, no other text; a program that matched the 3.3.0 words matches
  none.
- **A stream whose block ended before it is told so by the client (Huly QB-1283).** `query_stream()`, its DECLARE or
  FETCH not sent because the client saw the block its cursor lives in end (Fixed), fails with SQLSTATE `34000`, severity
  `ERROR`, and `what()` the client's sentence: `query_stream: the block of this stream's cursor "<name>" ended before
  the stream did -- nothing more of the stream was sent; <N> row(s) delivered`. No server field accompanies it --
  `server_fields()` is null: the server was sent nothing. What 3.3.0 answered differs by statement. A FETCH, sent, got
  the server's `34000` `cursor "<name>" does not exist`, with its fields -- the code this one keeps. A DECLARE, sent
  into no block, got the server's `25P01` (`DECLARE CURSOR can only be used in transaction blocks`, PostgreSQL 18.7);
  sent into a block begun since, it succeeded, in another's block. So a program that matched `25P01` for a stream begun
  while its block was ending now reads the client's `34000`, its DECLARE not sent; one value says, for either statement,
  that nothing more of the stream was sent.

- **A connection string's characters, and a connect form given one it refuses (Huly QB-1283).** Relative to 3.3.0: a
  `=` in the user and the password is sent as written (3.3.0 dropped it: a password that ends in `=` was not the one
  sent); a socket's path keeps its `=` (3.3.0 dropped it: `socket:///tmp/a=b/...` named `/tmp/ab/...`); a `=`
  anywhere else before the `]` but the alias' -- the host and port included, with or without credentials before them
  -- is refused, naming the place (3.3.0 dropped it: `tcp://h=1:5432[db]` named the host `h1`); a `?` in the host and
  port, with or without credentials, or inside the brackets is refused, naming the place (3.3.0 kept it in the
  address or in the database's name, and the address dropped what followed it); a host with no `[database]` after it,
  or a `[database]` with no `]`, is refused (3.3.0 dropped the host, or the database's name, and accepted the string);
  a socket's path keeps its `=` after credentials too; an IPv6 address is written without brackets, its port last
  (`tcp://u:p@::1:5432[db]`, the form that reached it in 3.3.0 and does now), and `[::1]:5432[db]` is refused, naming
  that form (3.3.0 read `::1` as the database and connected nowhere), as is `[::1][db]`, and one written with no port
  (`::1[db]`: its last group read as the port, 3.3.0 connected nowhere); a `=` is kept in a socket's path that begins
  with `/` only; `ssl_verify=full` on a type that makes no TLS (`tcp::database`, a socket) is refused before any link,
  naming the TLS type, in the string and on the struct alike, as `channel_binding=require` is (3.3.0 ignored it there:
  see Security); white space before the `]` is stripped, as through
  3.3.0, and is now
  documented, with every character a string cannot carry (it has no escaping; the struct's fields carry any byte).
  `connect(dsn)`, `connect(dsn, raw_io)` and `connect_with_retry(dsn, policy)` answer `false` at once for a string
  they refuse, never throwing (3.3.0, read, let the parser's exception out of each while the connection was idle or
  down -- a scheme with one slash, `tcp:/host` --, and read no string otherwise): `error()` names the refusal, but on
  a ready connection, whose session and `error()` are left as they are and the refusal logged;
  `connection_options::parse()` and the `_pg` literal still throw, naming it. `connect()` with options decides at its
  call what it answers: one made while another connection, handshake or run is in progress answers `false`, even when
  it is awaited after that handshake made the session ready (3.3.0, read, answered `true` there, under the other
  call's options); on a ready connection, "equal options" compares `require_auth` as the list it parses to. Cases:
  `AnEqualsSignInTheUserAndThePasswordIsKept`, `AnEqualsSignOrAParameterListWhereItWouldBeIgnoredIsRefused`,
  `WhatTheHostCarriesIsAppliedOrRefused` (`tests/unit/dsn/dsn-parse.cpp`), `AConnectFormAnswersFalseForAStringItRefuses`,
  `ConnectDecidesAtItsCallWhatItsAwaiterAnswers`, `EqualOptionsCompareRequireAuthAsTheListItParsesTo`.

- **A connection string, `connect()` on a ready connection, and SCRAM-SHA-256-PLUS on a link that is not TLS: three
  behaviours that differ from 3.3.0 (Huly QB-1283).** Relative to 3.3.0: any text after the database in a connection
  string is refused, naming it -- but white space, and the parameter list of `channel_binding`, `require_auth`
  and `ssl_verify` (3.3.0 accepted and ignored every character there: a string carrying `?channel_binding=require`
  parsed with the default, measured); `connect()` with options -- a struct or a string -- on a ready
  connection answers `true` only when the session was made under equal options, else `false` at once, the session left
  as it is and the field that differs logged (3.3.0 answered `true` and kept the session's options, `ssl_verify`
  included) -- equal to those its connect was given, whatever `enable_keepalive()` set or a reconnection did since --;
  SCRAM-SHA-256-PLUS offered on a link that is not TLS is refused whatever else is offered, libpq's rule -- a
  proxy may have stripped the encryption -- (3.3.0 answered SCRAM-SHA-256 with `n,,` beside it). Cases: the connection
  string's refusals (`tests/unit/dsn/dsn-parse.cpp`), `ConnectOnAReadySessionAnswersTrueOnlyUnderEqualOptions`,
  `TheLastConnectsOptionsStayEqualWhateverKeepaliveIsSetSince`, `EveryFieldOfTheOptionsButTheAliasCounts`,
  `ChannelBindingEveryCell` (its cleartext rows) and `ScramPlusAloneWithNoChannelBindingIsARefusal`.

- **A `Database` that ends its connection keeps no half-closed descriptor (qb-io, Huly QB-1270).** Since 3.3 a
  `disconnect()` shut the sending side down and the object kept the descriptor until it was destroyed or connected
  again. The descriptor now leaves the object when its teardown completes: the thread's loop sends the FIN -- the
  server reads EOF and the backend leaves `pg_stat_activity` at once, as before --, reads and drops what the server
  still sends, and closes the descriptor on the server's EOF, a socket error or qb-io's close bound (2 s by default).
  The change is qb-io's and is described in qb's CHANGELOG; this module's sources are untouched and its reference
  says the new behaviour (`llm/qbm-pgsql.llm.api.md`, `disconnect()`).
- **The SCRAM exchange belongs to one connection and keeps the protocol's order (Huly QB-1286).** The exchange is made
  with each link and ends with it -- lost, refused, disconnected, an attempt that failed. `scram_authenticated()` and
  `used_channel_binding()` describe the current link's, once it finished, and read false when there is no link. Each
  authentication message is accepted in the state of that exchange that expects it, and nowhere else. The server-first
  message is read as RFC 5802 writes it -- `r=`, `s=`, `i=` in that order, no mandatory extension `m=`, a base64 salt, a
  count with no leading zero -- before any proof is computed, and the proof is made over it as received; a final message
  that carries `e=` is refused with the server's value in the text. `AuthenticationOk` is accepted once the exchange
  begun on the link has finished, and no request is answered after it. What `require_auth` and `channel_binding` say is
  read first, for every request and in every state, the method of an `AuthenticationSASL` being the mechanisms it names.
  A request that has no place where it comes -- another method once the client-first has left, a second
  `AuthenticationSASL`, a continuation with no client-first, a second final message, an `AuthenticationSASL` that names no
  mechanism, anything but `AuthenticationOk` once a password request was answered -- fails the attempt, and nothing is
  sent for it.
- **A connection's start-up reads the start-up's messages, and no other (Huly QB-1286).** As libpq does: before
  `AuthenticationOk` an authentication request, an ErrorResponse or a NegotiateProtocolVersion; from it to the first
  ReadyForQuery, BackendKeyData, ParameterStatus, NoticeResponse, NotificationResponse, an ErrorResponse and the
  ReadyForQuery. Any other message fails the attempt, `error()` naming its type (`a CommandComplete before AuthenticationOk: a protocol
  violation`), and nothing of it -- nor of what is read after it on that link -- is applied. A ReadyForQuery before
  `AuthenticationOk` fails the attempt when it arrives, not at the attempt's deadline, and so does a
  NegotiateProtocolVersion: this client asks for protocol 3.0 and for no option, so there is nothing to negotiate. An
  `on_notice` handler hears the notices that follow `AuthenticationOk`; a notification received there -- a login event
  trigger that listens has one sent, from PostgreSQL 17 on -- is delivered once the session is ready.
- **A reconnection run ends on a verdict of authentication (Huly QB-1286).** The server's (SQLSTATE class 28, 3D000);
  this connection's, when the link did not finish the exchange its options require or, by what it offers, cannot; the
  application's, when its `on_connected` hook refuses the session. The rest is one more attempt, as the policy allows: a
  link refused or lost, a certificate the client refuses, a busy server (53300, 57P03), a message the protocol does not
  allow where it comes.

### Fixed

- **A text that holds a null byte is refused before it is sent, by its name (Huly QB-1284).** PostgreSQL's protocol ends a
  text with a null byte: a query, the name of a statement or of a savepoint, a channel, a payload or a text of the startup
  that holds one cannot be said, and 3.3.0 sent it as it was. It now fails its own operation with a `client_error` that says
  which text and where (`the statement's name holds a null byte, at offset 3: PostgreSQL ends a text there`); nothing of it
  is sent, and the session goes on. In the user, the database, a startup option or a password sent as text, it refuses the
  connection, and a reconnection run ends there. A parameter's value may hold null bytes, as before. A message longer than its
  length can say (2 GiB) is refused the same way, and the `std::length_error` of a value too long for its own names it:
  `parameter $3 is longer than ...`.

- **A coroutine type of the program may be destroyed at any moment of a query or of a `connect()`, its wake queued too (Huly
  QB-1292).** The module wakes the coroutine that waits by queuing it, and the loop resumes it later. Destroyed in between,
  a `qb::io::async::task` leaves the queue; a coroutine of another type stayed there and the loop resumed freed memory; in
  3.3.0 too. The wait now takes back the wake it queued, and only that one: a coroutine that goes on after it and queues
  itself keeps its own. Witnessed in `qbm-pgsql-test-system-queued-wake-teardown`.

- **A connection that is refused memory answers (Huly QB-1284).** An allocation refused while a connection was being
  made ended the coroutine that made it, which nobody awaits: `connect()` never answered, the connection stayed
  `connecting` for good, a reconnection run stopped where it was, and an adopted transport stayed open; in 3.3.0 too. It
  is now an attempt that failed: `error()` names the memory, the policy's next attempt follows, and with none left the
  connection is `down` and `on_down` says so. Refused before the attempt begins, the call throws `std::bad_alloc` and
  the connection is as it was. Two refusals of memory were read as verdicts, and no longer are: a SCRAM server signature
  there was no memory to check, as a server that does not know the password (`handshake_refused`, which no attempt
  follows), and a connection string there was no memory to read, as a string that is refused (`false`). A gap marker or a
  NOTIFY that a `notify_co_consumer` has no memory to queue is a hole its stream tells later. Witnessed one allocation at
  a time in `qbm-pgsql-test-system-connect-alloc-failure` and `qbm-pgsql-test-system-scram-alloc-failure`.

- **`socket://` connects, as `unix://` does (Huly QB-1283).** The documents give a Unix socket as
  `socket:///tmp/.s.PGSQL.5432[db]`; the string parsed and no connection was ever made, qb-io knowing that scheme as
  `unix` alone, which no document named. The two spellings are now one: at each place the client dials -- a connection, a
  reconnection run, `cancel()`, `cancel_async()` --, on a ready connection given options, and in the string, where a path
  that begins with `/` keeps its `=` and its `:` by either (a path with two `:`, as a Cloud SQL proxy's
  `/cloudsql/project:region:instance/.s.PGSQL.5432`, is no IPv6 address). `connection_options::schema` keeps the spelling
  the program wrote. Cases: `AUnixSocketIsDialledByEitherSpellingOfItsScheme`,
  `AUnixSocketsPathIsKeptByEitherSpellingOfItsScheme`, and on the server's own socket
  `AUnixSocketIsReachedByEitherSpellingOfItsScheme`.

- **A TLS handshake that fails says why (Huly QB-1283).** `error()` read `connection / TLS handshake failed` for a server
  whose certificate the client refused (`ssl_verify=full`) as for a port nobody listens on, in 3.3.0 too. The reason that
  TLS gave now follows those words, where it gave one: `connection / TLS handshake failed: certificate verify failed:
  self-signed certificate`. A program that compares the whole text compares its beginning instead.
- **The keepalive `enable_keepalive()` asks for holds over a `connect()` given a string or options (Huly QB-1283).**
  Set before `connect(dsn)`, as `readme/connection.md` shows it, or before `connect(options)`, `connect_with_retry()` or
  an adoption given either, it was lost: the options taken put their own keepalive in its place, none for a string. The
  keepalive asked for last is now every later link's: a string, or options whose `keepalive_interval` is 0, leave what
  `enable_keepalive()` set -- `enable_keepalive(0)` is how to have none --; options that carry a keepalive replace it, as
  in 3.3.0. Case: `TheKeepaliveAskedForLastIsEveryLaterLinks`.

- **A callable given by name is alive when its statement calls it (Huly QB-1284).** 3.3.0 keeps a reference to it:
  `auto cb = [...] {...}; db.execute(sql, cb);` in a function that returns before the answer -- in an actor, almost
  every call -- calls a dead object, for every callable of the callback API but the success callable of `listen`,
  `unlisten` and `unlisten_all`, which 3.3.0 copies. `with_transaction` keeps a reference to its body, a temporary
  included: `auto unit = with_transaction(db, [...] {...});` awaited a statement later runs a closure that has ended.
  The statement and the unit now own what they are given, but for what Changed lists as kept by reference, on every
  path that calls or drops it: an answer, a refusal inside the call, a block rolled back, a callback that throws, the
  session's end.

- **Floating-point text uses PostgreSQL's default notation.** Binary `results.json()` cells and text parameters,
  including array elements, use plain decimal for exponents −4 through 5 for `float4` and −4 through 14 for
  `float8`. Other exponents use scientific notation. For example, `100000::float8` reads as `100000` where
  3.3.0 writes `1e+05`, and `1234567::float4` reads as `1.234567e+06` where 3.3.0 writes `1234567`. The digits
  are the server's too where the shortest decimal lies exactly halfway between the value and a neighbour, which
  PostgreSQL does not write: `1e23::float8` reads as `9.999999999999999e+22` and `3e10::float4` as
  `3.0000001e+10`, where 3.3.0 writes `1e+23` and `3e+10`. Every text still reads back as the same value.

- **`results.json()` preserves the shape of every supported binary array.** It writes up to six dimensions,
  including all lower bounds when any differs from 1. For example, a binary `int4[]` can read as
  `[1:2][0:1]={{1,NULL},{3,4}}` where 3.3.0 throws `field_type_mismatch`. Typed vectors remain one-dimensional.

- **`results.json()` quotes binary `json[]` and `jsonb[]` elements only where PostgreSQL does.** For example,
  `{1,"null",NULL}` replaces 3.3.0's `{"1","null",NULL}`. JSON `null` stays quoted and SQL NULL stays bare.
  A program that parsed the always-quoted form now reads a bare element where PostgreSQL omits the quotes.

- **`results.json()` quotes binary `text[]` and `varchar[]` elements only where PostgreSQL does.** For example,
  `{apple,banana}` replaces 3.3.0's `{"apple","banana"}`. The literal keeps array dimensions, bounds and SQL NULLs.

- **`results.json()` writes binary intervals in PostgreSQL's default `postgres` style.** It splits months into
  years and months, marks sign changes and omits a zero clock after calendar fields. A day reads as `1 day`
  where 3.3.0 writes `1 day 00:00:00`. The same rules apply to `interval[]`.

- **`results.json()` keeps the full offset of a binary `timetz`**, including array elements. It writes whole
  hours as `+02` and retains seconds such as `-00:00:01`, which 3.3.0 rounds to `+00:00`.

- **`results.json()` drops trailing fractional zeros from binary times and timestamps**, including those with a
  time zone and array elements. A half second reads as `.5`, where 3.3.0 writes `.500000`. Parameters keep all six places.

- **Text intervals retain their calendar fields.** `qb::calendar_interval` reads the default PostgreSQL text and the
  module's parameter text, including negative parts and infinities. A duration reads the full interval with the same
  calendar fold and range checks as binary. In 3.3.0 it takes only the leading number as seconds or returns zero.
  For other styles with calendar fields, use `SET IntervalStyle = postgres` or a prepared statement.

- **A timestamp or a date is itself or an error, never another one (Huly QB-1284).** A `qb::wall_time` does not hold every
  timestamp PostgreSQL does: on Linux `'9999-12-31'::timestamptz` was read as the year 1816, and written back as it;
  `infinity` was a date in the past everywhere. Both now throw `error::client_error`, which names the value and the way
  out (`column::text`, or `column::date` read as a `qb::date`, which holds the year 9999 on every platform), for a
  column, an array's element and an optional, and so does a parameter PostgreSQL has no value for. Years before the
  year 1 are written and read as PostgreSQL's (`0044-03-15 BC`).
- **A column reads the same from `query()` as from a prepared statement (Huly QB-1284).** `query()` returns text, whose
  converters answered a default for what they could not read: `'infinity'::date` was 1970-01-01, `'0044-03-15 BC'` the
  year 44, `time '14:30:45.5'` five microseconds past the second, an `interval` its first number as seconds. Each now
  gives the binary form's value or throws `error::client_error`; an `interval`'s text always does. So do a `date`,
  `time`, `timetz`, `interval` or `numeric` binary value of another width, and a `bool`, `uuid` or `bytea` text that is
  none.
- **A time of day reads as PostgreSQL reads it (Huly QB-1284).** In a `time`, `timetz` or timestamp text, a fraction of
  seven to nine digits is rounded to the microsecond (`12:00:00.123456789` was 12:02:03.456789), and a time past
  `24:00:00`, a minute or a second past its last and a negative field throw `error::client_error`: `25:00:00` and
  `-1:00:00` were read as times.
- **`results.json()` writes every date PostgreSQL holds, as PostgreSQL does (Huly QB-1284).** It went through
  `qb::wall_time`: on Linux `9999-12-31` was exported as 1816. The text is made from the value itself: the same octets as
  before for a date the clock holds from the year 1 on, the real year past it, `infinity` and `-infinity`, and before the
  year 1 the text of a text column (`0044-03-15 BC`, which was `-043-03-15` from a prepared statement alone).
- **`long` and `long long` both bind and read, on every platform (Huly QB-1284).** Only the one that is `int64_t` was mapped:
  a program that wrote `long long` compiled on macOS and Windows and not on Linux, one that wrote `long` the reverse. A
  signed integer is now mapped by its width, whatever its name -- `integer` for the four octets of a `long` on Windows,
  `bigint` for eight --, on its own, in an optional and in an array. What was mapped is unchanged.
- **A SQL file is read octet for octet on every platform (Huly QB-1284).** The four commands that take a path opened it
  in text mode: Windows ended it at the first 0x1A octet and dropped the CR of each CRLF inside a string.
- **`execute(...).await()` reports the failure of the statement it covers, whatever that statement's callback queues
  after it (Huly QB-1283).** A statement refused at its turn as the program queued it -- inside `execute()`, before
  anything of it left: an unregistered prepared statement, the COMMIT of a block lost with its session -- whose error
  callback queued more work was reported ok by the `await()` that followed: it found work queued at entry, reset the
  connection's result and reported its own window, the queued work's (3.3.0 did the same: run, an unregistered prepared
  statement whose error callback queues a `SELECT 1`, `await()` true). Such a failure, written by the program's own call
  on a ready session outside the loop's run -- no coroutine drained or resumed, no watcher or timer running (libev's
  depth), no deferred call drained, inside the loop or at a run's tail (qb's `listener::is_draining_deferred()`, the same
  train), no `await()` of the connection, its read dispatch, its drain or its hooks on the stack -- is
  now reported by the `await()` chained on that call whatever is queued at entry. Everything else keeps 3.3.0's rule, an
  `await()` reports its own work, never an earlier operation's: another call of the program before that `await()`
  (`execute(a).execute(b).await()` is two calls, as two statements are), a turn of the loop -- one event it counts --, or
  another run of the program's code on a core -- the next event handler, tick callback or replayed event, of this actor
  or of another one that shares the connection --, makes that failure an earlier operation's; one written while the loop runs -- by a coroutine, a timer, a deferred
  call, a callback -- is told to its own caller only; a failure found with nothing queued is reported as 3.3.0 did; a
  chain with no failure is ok. The mark is the loop's count of events at the failure and the run the core was in (qb's
  `current_run()`, the same train), kept beside the connection's
  found cause; a statement the program queues pays one test of it. Cases (`tests/system/connection/startup-error.cpp`):
  `AnAwaitReportsTheFailureOfTheStatementItCoversWhateverItsCallbackQueues` (an unregistered prepared statement and a
  lost block's COMMIT, their callback queuing a `SELECT 1` or nothing; a statement that succeeds and queues one), red
  before on its two queuing rows; `AnAwaitReportsItsOwnCallsWorkNeverAnEarlierCallsHandledRefusal` (a refusal told to its
  error callback, then another statement or the chain going on, awaited: ok, as 3.3.0; a bare `await()` after an event
  of the loop's own: ok) and
  `AFailureWrittenWhileTheLoopRunsIsToldToItsOwnCallerOnly` (a coroutine, a timer, a deferred call: main's `await()` of
  its own SELECT, or of what the error callback queued, ok; another coroutine's in the same turn, another deferred
  call's in the same drain, ok; an `await()` that finds nothing queued reports it, as 3.3.0), each red on its queued
  rows when every failure written outside the read dispatch was marked for the connection's next `await()`, the
  same-drain row red too when a deferred call drained at a run's tail was not read as the loop's; the nine of
  `tests/integration/api/await-in-actors.cpp` (one or two actors on a core: a refusal in a handler, a tick callback or a
  replayed event, a bare `await()` in the next one: ok, as 3.3.0; chained on the refused call: its failure), four red
  when the mark was the loop's count alone; `AFailureFoundAtEntryIsReportedByAnAwaitThatFindsNothingQueued`
  still holds 3.3.0's rule.
- **A coroutine of the module resumed after its connection's destruction reads nothing of it (Huly QB-1283).** A
  session's end hands the frames its drain failed to the scheduler; a connection destroyed before the scheduler's next
  pass -- at once, or deferred from a hook as the hooks' text prescribes -- was read by them when they resumed:
  `query_stream()` after any of its waits, `with_transaction` after its body or its COMMIT, the notification receiver
  after a gap was handed to it. Each now holds its connection's liveness by value and reads it after each resumption
  before it touches the connection -- a hold that costs no atomic operation: its copies share a plain count, on the
  thread of the connection's loop (`detail::liveness`); a frame that finds it gone is told `connection is not
  established; query rejected (the handle is disconnected)` wherever it waited -- the gate, its BEGIN, a FETCH, the
  body, its COMMIT --, never the words the session's end failed its statement with (`database disconnected by client`),
  one answer written once (`resumed_error()` beside `while_alive()`). At v3.3.0, read, not run: `query_stream()`'s CLOSE
  after a FETCH the drain failed, and `with_transaction`'s COMMIT after its body, read the destroyed connection. Cases
  (`tests/system/connection/startup-error.cpp`, on the suite's responder, under AddressSanitizer):
  `AStreamWaitingAtTheGateResumedAfterItsConnectionsDestructionTouchesNothing` and the five beside it, each told that
  one answer; `AUnitWhoseBodyAbortsOnItsReplyResumedAfterItsConnectionsDestructionIsToldTheRefusal` and the two beside
  it -- a body that throws `transaction_abort{reply.error()}` as with_transaction's text prescribes, the COMMIT of a
  block plain SQL left open after the body ended its own, the ROLLBACK of a block a failed statement left failed --, and
  `AUnitWhoseBeginWasDroppedAtItsTurnResumedAfterItsConnectionsDestructionIsToldTheRefusal` (not the nesting refusal),
  told the same; `AUnitWhoseBeginWasAnsweredResumedAfterItsConnectionsDestructionRunsNoBody` (its BEGIN answered, the
  connection destroyed in the same loop turn: no body runs),
  `AReceiverHandedAGapResumedAfterItsConsumersDestructionReadsNothingOfIt` (a gap marker handed to a parked receiver,
  the consumer destroyed before its turn).
- **A stream whose block ends before the streams end it is told how it ended, never ok for a block the streams did not
  see committed (Huly QB-1283).** The last stream out of the streams' own block reads the block's record at its sync
  point: open, it sends the COMMIT (or the ROLLBACK); ended by a COMMIT, it is told ok. Ended otherwise before that end
  went out, the block was not committed by the streams, and the stream was told `ok`. Its session's end -- every row
  delivered, the CLOSE answered by nobody, `disconnect()` or a lost link -- is told `connection is not established;
  query rejected (the handle is disconnected)`: the words 3.3.0 told for that play (its COMMIT, queued on the handle
  that was down, refused), and those `with_transaction` tells for its own block lost the same way. A COMMIT of that
  block in flight when the session ended: its outcome is unknown (SQLSTATE 08007, below). A ROLLBACK or a failed end
  of another coroutine: the stream's end was not sent (SQLSTATE 34000, `the block of this stream's cursor ... ended
  before the stream did`), where 3.3.0 sent its COMMIT on an idle session, warned 25P01, and told ok. Cases
  (`tests/system/connection/startup-error.cpp`): `AStreamWhoseSessionEndsBeforeItsBlockIsCommittedIsToldTheRefusal`,
  `AStreamsBlockEndedByAStatementNotOfTheStreamsIsToldItsEnd` (another coroutine's ROLLBACK: told 34000; its COMMIT:
  ok). A stream that is not the last one out returns once its own work is done, as in 3.3.0: its `ok` says its rows
  were delivered -- its cursor closed, or gone with its session when its CLOSE was not answered --, never that the block
  was committed: the block's fate is told to the last one out (`readme/queries.md`;
  `AnEarlierStreamWhoseCloseIsLostWithTheSessionIsToldItsRowsTheLastOneOutTheBlock`).
- **A COMMIT in flight when its session ends is told that its outcome is unknown (Huly QB-1283).** A COMMIT, END or
  PREPARE TRANSACTION that left the client, and whose answer the session's end took (the link lost, `disconnect()`), may
  have run on the server. The statement, the unit or the last stream whose end it was, and the end of that block on a
  later session, are told SQLSTATE 08007 (`sqlstate::transaction_resolution_unknown`): `... the transaction may have been
  committed (its outcome is unknown)`, or, for a PREPARE TRANSACTION, `... the prepared transaction may exist on the
  server`. 3.3.0 said `database disconnected`. A string that the server's FATAL answered is told that FATAL, as in 3.3.0;
  the refusal of the next COMMIT says the doubt. A string of several statements is read to its last statement that ends
  or opens a block, and where the server may have read it in two ways the answer is the one that promises less
  (`readme/transaction.md`). A program that must know reads its data, or ends the transaction it prepared with COMMIT
  PREPARED or ROLLBACK PREPARED.
- **The end of a block lost with its session is refused, never told ok (Huly QB-1283).** A block opened by `begin()` or
  by plain SQL -- no unit's, no stream's -- whose session ended holds nothing on the next session. 3.3.0 sent the
  program's `commit()` there: PostgreSQL ended nothing, warned 25P01 and answered COMMIT, and the program was told ok, its
  rows never committed. Now the first string that would end a block before it opens one is refused, never sent, once, on
  whatever session or server comes next: `transaction block lost with its session; query rejected (nothing done in that
  block, the last one of the session, was committed)`, a `connection_error`; a ROLLBACK goes out and is told ok. Where the
  end of that block was in flight when the session ended, the refusal is the doubt above, SQLSTATE 08007, and a ROLLBACK
  is refused with it. A string that began a block and ended it, sent outside any other (`BEGIN; ...; COMMIT`), leaves none:
  the doubt is told to it alone, and the next COMMIT is sent, as 3.3.0 sent it. A BEGIN answered first ends the record.
  `await()` reports the refusal, whatever the statement's callback does. A program that reconnects begins its transaction
  again; which strings are refused, and how they are read, is in `readme/transaction.md`.
- **A unit of work acts on its own transaction, on the server's word: a failed COMMIT no longer ends another unit's
  transaction (Huly QB-1283).** `with_transaction` sent ROLLBACK after any failed COMMIT, deciding when its coroutine
  resumed. A COMMIT that RAN and failed -- a deferred constraint, a serialization failure, `E | Z:I` -- had already
  ended the block and left the session idle; another unit of work of the application that began its transaction on the
  same connection before that coroutine resumed had that transaction ended by the ROLLBACK: its statements then ran
  alone, each committed, while it was told "failed, rolled back" (PostgreSQL 18.7, a deferred foreign key: the other
  unit's first row committed in 99 rounds of 100 for a unit that waits for the connection to leave the block, 100 of
  100 for one that retries when refused); a wrapper destroyed in the middle of its body -- a caller's deadline -- left
  its block open on the connection, every later `with_transaction` refused. 3.3.0, read, has both. Now the unit's BEGIN arms a record of the block it opens -- only a BEGIN that
  OPENED it; a unit begun while another unit's BEGIN is queued, or a block is open, is refused at its entry and sends
  nothing (3.3.0, run on PostgreSQL 18.7, sent its BEGIN -- its mode and its statement timeout with it -- into the other
  unit's block and ran its body there: a READ ONLY unit begun beside a unit that inserts made that unit's INSERT fail,
  25006, and both were told success, the row not committed); a block opened after its entry and before its BEGIN's
  turn -- by `begin()` or a BEGIN in a string -- is known at that turn by the server's word, the status of the last
  ReadyForQuery, and the unit's BEGIN is not sent: the unit is refused; a stream there sends no BEGIN either and is that
  block's guest, as a stream that finds a block open at its entry is -- no BEGIN of a stream enters a block, and a
  stream whose BEGIN found a block open holds no seat among the streams. A stream knows the block its cursor lives in
  and sends nothing for it once the client has seen that block end: the connection counts every block end it sees -- a
  COMMIT, ROLLBACK or PREPARE TRANSACTION answered (COMMIT AND CHAIN included; a COMMIT or a PREPARE TRANSACTION wherever
  in its string), a ReadyForQuery that leaves a block, a session's end --, and a stream's DECLARE, FETCH and CLOSE are
  sent at their turn only while that count is its block's: a DECLARE or a FETCH not sent fails the stream (see Changed),
  a CLOSE is dropped. A cursor closed under a stream while its block lives (CLOSE ALL, ROLLBACK TO SAVEPOINT past its
  DECLARE) is the server's to tell, its 34000, and no CLOSE follows it. What the count does not see is said in the
  streams' end, below. Before, a stream cut by its block's end sent its next FETCH and its CLOSE: the CLOSE failed inside whatever
  block came next and aborted it (PostgreSQL 18.7: a second unit of work rolled back, its INSERT 25P02; a stream begun
  there 25P02, no row; a plain block's COMMIT answered ROLLBACK; run at v3.3.0 too), and a stream whose BEGIN found a
  block open kept a seat, so the next stream declared its cursor in no block (25P01). Nothing is refused to a stream
  that 3.3.0 ran; the order and the number of messages of a program 3.3.0 ran are unchanged where no block is open and
  no stream's frame is destroyed (a stream begun after one was: next entries) --; the connection updates that record at the messages of
  the statements that run in the block, and lets it go where the block ends; every decision is taken at a sync point --
  once each statement queued before has had its ReadyForQuery -- on that record: after the body, COMMIT if open and
  sound, ROLLBACK if failed; if the body ended it, its outcome (success for a COMMIT, a ROLLBACK, a PREPARE TRANSACTION
  the server accepted, the server's error for one answered against it), and a block plain SQL opened after it is ended
  by what the unit answers (next entry); after a failed COMMIT,
  ROLLBACK only if its ReadyForQuery said `E`. `query_stream`'s own block takes the same rule: it rolls back a COMMIT an
  ERROR pre-empted (before, it sent nothing, and the next stream joined the failed block). A wrapper's frame destroyed
  leaves its block to the rule of an abandoned block (Fixed, below). What a connection with no wrapper and no stream
  pays for the blocks' records, their count of ends and the status the client keeps, read in the source against v3.3.0,
  not measured: at each statement it sends, the callback-depth test, the walk of its node's ancestors -- for a node
  under the root, three reads of a node's parent, one virtual call (did its block fail) and the loop's tests --
  and the test of what it found, the test of its node's turn flag and one store (the next tag is its first); at each
  CommandComplete, the first-tag exchange, one null test (a kept block), a live-session test on the LISTEN line and
  another on the BEGIN line, the BEGIN test (a length, then up to two comparisons) and, on its string's first tag with a
  query in flight, up to three comparisons (ROLLBACK, COMMIT, PREPARE TRANSACTION; an 8-byte tag such as `SELECT 1`
  reaches the byte comparison with `ROLLBACK`) -- on a later tag, two length compares instead; at each ErrorResponse,
  one null test and the live-session, status and query tests; at each ReadyForQuery (the re-preparation path's
  included), one null test, two comparisons of the statuses with `I`, and one exchange (an end's error owed). The sync
  point after a unit's body and before the last stream's end is reached at once when nothing is queued on the
  connection -- every statement queued before has had its ReadyForQuery: a statement completes there, its node goes in
  the same handler --, with no node and no pass of the scheduler; a body that awaited its statements reaches it so, and
  a unit queues its COMMIT before a coroutine its body began and did not await runs, as 3.3.0 did. Measured on macOS
  (AppleClang, Release; instructions the client process retired per operation, user and kernel, against a local
  PostgreSQL 18.7; medians of 18 interleaved runs of 4000 to 20000 operations each, the same probe built at each ref):
  a `with_transaction` of one statement 221.9k against 221.0k at v3.3.0 (226.7k with that sync point always awaited),
  a one-row `query_stream` 371.5k against 370.9k (375.4k), a plain statement 78.6k against 78.6k and a
  `begin()`/`execute()`/`commit()` 219.0k against 218.8k -- every difference inside the runs' spread (about 1 %). Cases
  (`tests/system/connection/startup-error.cpp`, on the suite's responder):
  `AFailedCommitThatEndedItsBlockEndsNoOtherUnitsBlock`, `ABodysOwnCommitThatFailedIsTheFailure`,
  `ABodyThatEndedItsBlockOwnsItsOutcomeAndTouchesNoOtherUnit`, `TwoWithTransactionsBegunInOneDrainRunOneAtATime`,
  `AWithTransactionWhoseFrameIsDestroyedLeavesNoBlockOpen`,
  `ACallersDeadlineOverAHeldReadyForQueryLeavesTheBlockToTheRule`, `AStreamsOwnBlockEndsByTheServersWord`,
  `AnAbandonedBlockSurvivesEveryTeardownOrder`; on PostgreSQL itself
  (`tests/integration/transaction/transaction-advanced.cpp`): `AFailedCommitThatRanEndsNoOtherUnitsTransaction` (20
  rounds a row: the other unit waiting, retrying, beside a stream, and a control),
  `ABodyThatEndsItsBlockIsToldHowItEnded` (300 rounds, a dry run, COMMIT AND CHAIN),
  `ARefusedUnitSendsNothingIntoAnotherUnitsBlock`.
- **A COMMIT that fails in a unit's body is the unit's failure, and nothing the body did after it is committed (Huly
  QB-1283).** In 3.3.0 a body whose own `COMMIT` failed -- a deferred constraint, `E:23503 | Z:I` -- was told
  success, its rows not committed; and a body that went on to open a block of its own by plain SQL (`COMMIT; BEGIN;
  ...`) had that block committed by the unit's final COMMIT while being told success (PostgreSQL 18.7, run). Now the unit answers the
  server's error, and it ends the block plain SQL left open on its own session by what it answers: COMMIT when it
  answers success, as 3.3.0 did -- that COMMIT's failure is then the unit's --, ROLLBACK when it answers a failure -- its
  own block's failed end, an exception, `transaction_abort` --: what the unit sends commits nothing of a unit told it
  failed; a COMMIT its body sent itself stands. On a session it did not begin in -- its link lost, the connection
  connected again -- the unit's END sends nothing, and a block plain SQL left open on the unit's session, lost with
  it, was never committed: the unit answers `connection is not established; query rejected (the handle is
  disconnected)`, as 3.3.0 did (its COMMIT refused on the handle that was down) -- or, that block's COMMIT in flight
  when the session ended, that its outcome is unknown (SQLSTATE 08007). The unit reads it from what its own session
  left, in the record its copy of the connection's liveness holds: whatever later sessions, its body or other
  coroutines do before it resumes, and after the connection's destruction as well. Its BODY holds the connection's own
  handle: a statement it sends after the loss goes on the connection's next session like any statement of the
  connection -- outside the unit, committed alone, or inside whatever block is open there, a block it opens there left
  open, ended by no unit. The first statement the body sent on the lost link was answered with the loss: a body that
  reads its replies stops there. The unit's own failure is the loss, whatever its body did after it.
  Cases (`tests/integration/transaction/transaction-advanced.cpp`):
  `ABodysCommitThatFailsIsTheUnitsFailure`, `AUnitCommitsTheBlockItsBodyBeganAfterEndingItsOwn`,
  `AUnitWhoseBodyThrowsRollsBackTheBlockItBeganAfterEndingItsOwn`;
  `ABodyThatEndsItsBlockAndBeginsAnotherHasThatOneCommitted` and
  `AUnitWhosePlainBlockIsLostWithItsSessionIsToldTheRefusal`, `AUnitsLostPlainBlockIsToldWhateverFollowsBeforeTheUnitEnds`
  (nothing on the next session, the body's SELECT, its BEGIN and INSERT, its refused COMMIT, another coroutine's unit,
  another plain block lost) and `AUnitResumedAfterItsConnectionsDestructionIsToldItsLostPlainBlock` (the session ended
  by `disconnect()` then the connection destroyed, or ended by the destruction itself)
  (`tests/system/connection/startup-error.cpp`).
- **A unit of work no longer ends a stream's transaction (Huly QB-1283).** In 3.3.0 a unit whose body ended its block,
  then began a `query_stream` it did not wait for, committed at its end the block that stream had opened: the stream
  failed, "DECLARE CURSOR can only be used in transaction blocks" (PostgreSQL 18.7, run). A block a stream or another
  unit opened is its owner's: a unit never ends it, and the stream ends it. Case:
  `AStreamsBlockABodyLeavesOpenIsTheStreams` (`tests/integration/transaction/transaction-advanced.cpp`).
- **What the streams send for their own block goes out only while the client reads that block as theirs (Huly
  QB-1283).** `query_stream()`: every statement of the streams' own block -- DECLARE, FETCH, CLOSE, the last one out's
  COMMIT or ROLLBACK, the ROLLBACK the connection sends when the last stream's frame is destroyed, while its block is
  open or before its BEGIN was answered -- goes on the wire at its turn only while the connection's count of block ends
  is that block's AND the record the connection keeps of the block says it lives; a DECLARE or FETCH not sent fails the
  stream (see Changed), the others are dropped, and none of them goes through a unit's rule. Another coroutine's string
  can end the streams' block: `COMMIT AND CHAIN` or `ROLLBACK AND CHAIN` first in the string, `SELECT 1; COMMIT AND
  CHAIN` (counted, the record open again on the chained block), `SELECT 1; COMMIT; BEGIN` (counted, the record ended at
  the BEGIN's tag), `SELECT 1; ROLLBACK; BEGIN` (not counted -- a later ROLLBACK's tag is ROLLBACK TO SAVEPOINT's too
  --, the record ended): for each, nothing of the streams after the string, at every moment run -- the stream fetching
  (told at its next FETCH), the last one out's decision taken before the string was answered, its frame destroyed where
  it waits or before its BEGIN was answered --, and the block the string opened or chained stays open, its owner's. At
  v3.3.0, run on PostgreSQL 18.7 with each of these five strings and the one below, a row of the caller's after it, the
  stream sent its FETCH and its CLOSE into the block that followed, answered 34000 and 25P02, which failed it, then its
  ROLLBACK -- or, its rows all delivered, its COMMIT, answered ROLLBACK and read as success --: the caller's row lost
  every time. Not seen: `ROLLBACK AND CHAIN` later in a string (`SELECT 1; ROLLBACK AND CHAIN`), whose tag is ROLLBACK
  and whose block goes on -- the stream's next FETCH goes into the chained block and fails it (34000, the server's
  words), the last one out's ROLLBACK ends it, or its COMMIT commits it, and a destroyed frame's ROLLBACK ends it. A
  guest -- a stream of a block it found open, of which the connection keeps no record -- has the count alone: besides,
  `ROLLBACK` then `BEGIN` later in a string is not seen, and its next FETCH fails the block begun there. The other way,
  a `ROLLBACK TO SAVEPOINT` then a `BEGIN` in one string inside the streams' block (PostgreSQL warns 25001, the block
  goes on) reads as its end: nothing more of the streams is sent, and that block is left to the code that sent the
  string (v3.3.0, run, streamed on and committed it). Cases
  `TheStreamsSendForTheirBlockOnlyWhileTheClientReadsItAsTheirs`: on the suite's responder
  (`tests/system/connection/startup-error.cpp`), the six strings by those four moments, each cell asserting what the
  server read from the string on and whether a block is open after; on PostgreSQL 18.7
  (`tests/integration/transaction/transaction-advanced.cpp`), the six strings and the ROLLBACK TO SAVEPOINT one, the
  stream fetching, with a row of the caller's in its block, and COMMIT AND CHAIN after every row of a 5-row stream.
- **An abandoned block is ended where the queue places its end, a unit's as the last stream's: a retry delivers its
  rows, the same coroutine's next write stays (Huly QB-1283).** A unit's frame (`with_transaction`) or the last stream
  of the streams' block (`query_stream()`), destroyed by a caller's deadline or a lost `when_any`, leaves its block to
  one rule of the connection -- what is ended, what runs in the block and what outside, who waits and who is refused --,
  written once in readme/transaction.md ("One connection, one block", rule 3). At v3.3.0, read, not run: an abandoned
  unit's or stream's block stayed open -- a later write ran in it, never committed --, and a retry was that block's
  guest (a stream), was refused (a unit, the block open: `in_transaction()`), or sent its BEGIN into it (either, that
  block's BEGIN not answered yet: PostgreSQL warns 25001).
  Cases (`tests/system/connection/startup-error.cpp`, on the suite's responder):
  `AStatementQueuedAfterAUnitWasDestroyedRunsOutsideItsBlock` (its BEGIN not at its turn, in flight, its block open with
  a statement in flight), `AStatementQueuedAfterAStreamWasDestroyedRunsOutsideItsBlock` (the same for a stream, its
  BEGIN answered with an ERROR; another coroutine's INSERT queued before, rolled back),
  `AWriteAfterAStreamWasDestroyedRunsInTheBlockAnotherStreamStillShares`,
  `AUnitBegunAfterAStreamWhoseBeginWillNeverBeSentRuns`, `AnAbandonedBlockAfterTheSessionEndedQueuesNothing`,
  `AStreamBegunAfterAStreamWasDestroyedDeliversItsRowsInABlockOfItsOwn` (its BEGIN queued and not sent, a FETCH in
  flight, its next FETCH queued, its CLOSE in flight),
  `AStreamBegunAfterAStreamDestroyedBeforeItsBeginWasAnsweredRunsInABlockOfItsOwn`,
  `TwoStreamsBegunWhileAnAbandonedBlockIsEndedDeliverTheirRowsInOneBlock`,
  `AStreamBegunWhenAStreamsBeginStringFailedWaitsForThatBlocksEnd`,
  `AStreamWaitingForAnAbandonedBlocksEndIsToldTheConnectionsEnd`,
  `AStreamDestroyedWhileItWaitsForAnAbandonedBlocksEndLeavesNothingBehind`,
  `AStreamRetriedInsideTheCallersBlockIsItsGuestAndEndsNothing`,
  `AStreamDestroyedBeforeItsBeginsTurnInsideTheCallersBlockEndsNothingOfIt`,
  `ABeginDrainedBeforeItsTurnLeavesNothingCounted` (a unit's BEGIN, a stream's; a unit on the next session runs),
  `AUnitsFrameDestroyedAfterItsConnectionCallsNothing` (its BEGIN in flight, queued),
  `AUnitsFrameDestroyedAfterTheNodeItWasBegunOnEndsItsBlock`,
  `AUnitThatEndedOrNeverOpenedItsBlockQueuesNothingForIt` (its BEGIN failed, its COMMIT answered: the drain reports
  no ROLLBACK), `AStreamWhoseBeginFailedRaisesNoGate`,
  `WhatACallbackOfAStatementQueuedBeforeQueuesRunsAheadOfTheRollback`,
  `WhatACoroutineBeginsRightAfterItsUnitWasDestroyed` (a stream waits for the ROLLBACK and opens its own block; a unit
  is refused, then runs once it is answered), `AStreamBegunWhileTwoAbandonedBlocksEndWaitsForTheLast`,
  `AnAbandonedBlockItsRecordStillNamesIsEndedAndTheGateFalls` (the body chained it by COMMIT or ROLLBACK AND CHAIN: its
  ROLLBACK sent; the server refused that ROLLBACK: the block left failed, the streams let go as its guests),
  `AStreamsFrameDestroyedAfterItsConnectionTouchesNothingOfIt` (its BEGIN queued, in flight, a guest),
  `ABeginRefusedInTwoReadsLeavesNothingToEnd` (a unit, a stream), `SeededProgramsLeaveTheConnectionQuiet` (200 seeded
  programs of units, streams, callbacks, destroyed frames and sessions, the loop turned by the seed; once quiet, no BEGIN
  counted, no block open, the gate down, every unit told ok committed; a failing seed prints its replay),
  `AStreamWaitingAtTheGateResumedAfterItsConnectionsDestructionTouchesNothing` and the five cases beside it (a stream at
  its BEGIN, at its FETCH; a unit at its BEGIN, after its body, at its COMMIT: the session ended, the connection destroyed
  before the frame's turn), `AStreamWaitingWhenItsConnectionIsDestroyedIsNeverResumed`,
  `AHoldOfAnEndedSessionLeavesTheNextSessionsGateOpen` (the last one out's hold, an abandoned unit's point: each goes
  back with its owner at the session's end, which zeroes nothing; the next session's stream runs),
  `AStreamLetGoAsItsConnectionIsDestroyedIsToldTheRefusal` (a hold given back after the destruction emptied the gate
  counts nothing: the stream let go before it is told),
  `AUnitsBlockIsEndedWhereverItsChainLedIt` (its body's chain in flight; another coroutine's `COMMIT; BEGIN`),
  `TheStreamsBlockChainedByAnotherCoroutineIsLeftToIt`; on PostgreSQL 18.7
  (`tests/integration/transaction/transaction-advanced.cpp`):
  `AStreamDestroyedWhileItsBeginWaitedLeavesNoBlockForARetryOrAWrite`,
  `AStreamRetriedAfterItsDeadlineWhileItFetchedDeliversItsRows`.
- **A connection whose session ended is in no transaction (Huly QB-1283).** `in_transaction()` read the last
  ReadyForQuery of a session that had ended -- a block open when the link was lost or `disconnect()` ended the session
  --, true until a next link was installed, and a `with_transaction` begun then was told the connection was already in
  a transaction block, where it had no session at all. 3.3.0, run on PostgreSQL 18.7, does the same: a block open, the
  server ends the session, `in_transaction()` reads true and the next unit is told it would nest. Now a session's end --
  the link's loss, `disconnect()` -- ends what was the session's, its transaction status and the record of a unit's
  block, before any callback of the application runs: from the error callback of the statement the session ended under
  on, `in_transaction()` reads false, and a new unit is told the connection is not established. Case
  (`tests/system/connection/startup-error.cpp`): `WhatWasASessionsEndsWithIt`.
- **The server's error that ended a session is the connection's error, every attempt says how it ended, and a run
  that spends its policy says why its last attempt failed (Huly QB-1283).** A server that fails a session's startup
  sends a FATAL and closes the link. When the FATAL comes after AuthenticationOk, the session was live: 53300 for a
  role's or a database's `CONNECTION LIMIT` and for the reserved slots -- those of superusers and those of roles with
  `pg_use_reserved_connections`, two checks of `InitPostgres` --, checked once the role is authenticated (PostgreSQL's
  `InitializeSessionUserId`, `InitPostgres`, `CheckMyDatabase`; the `max_connections` refusal, "sorry, too many clients
  already", is raised when the backend takes its process slot, before authentication, and was never concerned). The
  link's loss, which fails the work in flight with `database disconnected`, also replaced the connection's error: a
  `connect()` refused for a role's connection limit read `down(peer)` and `database disconnected`, the server's reason
  and its SQLSTATE lost, where a missing database (3D000, a refusal) read as itself; a LISTEN replay the server failed
  was lost the same way, and so was the FATAL that ends a READY session -- 57P01 at a server's shutdown or a
  `pg_terminate_backend()`, 57P05 at `idle_session_timeout`, 25P03 at `idle_in_transaction_session_timeout`. Now the
  server's error that ENDED the session -- the startup's FATAL, a FATAL of a live session, of a handshake or a ready one
  (the backend exits after it), the failed replay's error -- is kept through the loss of the link that follows:
  `error()` holds its message, its SQLSTATE and its fields, in `on_disconnected` and once `down` with no policy --
  kept apart from `error()`, so a root `await()` that reset `error()` before the loss loses nothing (its status holds
  the FATAL) --; the query it answered fails with it, the rest of the work in flight and queued with `database
  disconnected`; a run
  then starts each attempt afresh, and a spent run carries ITS last attempt's error. A FATAL that answered a query of
  the handshake ends the attempt whatever the hook says: the hook resumed before the server's close was read, and a
  hook that returned true over it made a ready connection of the session the server had ended (`connect()` true,
  `on_connected` fired), one that returned false a refusal for good; it is one more attempt, its error the FATAL. So is
  a FATAL read with the startup's own ReadyForQuery -- a server stopped as the session came up, no hook, nothing
  listened, which became ready the same way --: the attempt is over before any hook runs. An
  ERROR the session went on after ended nothing -- a hook's query whose failure the hook tolerated, a ready link's
  query --: a link lost later reads as the loss; so does a FATAL a peer goes on after (a ReadyForQuery after it: not
  PostgreSQL). Every attempt now ends with an error of its own: a link the peer closed or reset before any answer, or
  bytes the protocol refused before AuthenticationOk, read `database disconnected` (with `down_reason()` `peer`, or
  `protocol`) where `error()` was a placeholder text; what the client's answer to an authentication request threw (a
  SCRAM message it cannot read, a server nonce that does not extend its own) is named, "the client could not answer
  the server's authentication: <what>"; an authentication request the client does not implement -- Kerberos V5, an SCM
  credential, GSSAPI, SSPI, a SASL mechanism other than SCRAM-SHA-256 -- is a refusal, `down` with
  `handshake_refused`, "the server asks for <it> authentication (code <n>), which this client does not implement",
  never one more attempt (it threw, and a run tried again what can never succeed), as a build without OpenSSL asked
  for SCRAM is -- that build now naming the SASL mechanisms the server offered, an OAUTHBEARER list refused in the
  same words as with OpenSSL --; so is SCRAM-SHA-256-PLUS offered alone on a cleartext link, which the client answered
  with SCRAM-SHA-256, a mechanism the server had not offered (now any -PLUS offer on a link that is not
  TLS is refused, libpq's rule: ### Changed); and so is SCRAM-SHA-256-PLUS offered on a TLS link that gives no end-point
  hash, with SCRAM-SHA-256 beside it or alone: "the server offers SCRAM-SHA-256-PLUS, which needs the TLS end-point
  hash, and this link gives none: no server certificate, a certificate whose signature has no digest of its own (Ed25519
  is the common case), or one whose digest cannot be computed". Whether that hash is empty is the peer's to decide -- it
  sends no certificate, one signed Ed25519, or one whose signature algorithm names a digest OpenSSL cannot compute
  (measured on OpenSSL 4.1.0: md2WithRSAEncryption or md4WithRSAEncryption written in the place of
  sha256WithRSAEncryption; a server presents such a certificate at its default security level, and a client that does
  not verify completes TLS 1.3 over it) --, and the client does not verify the server's certificate by default. Through
  3.3.0 that row was answered with SCRAM-SHA-256 and the gs2 flag `y` -- "the client supports channel binding and thinks
  the server does not" --, which a server that offered -PLUS must fail (RFC 5802 §6; PostgreSQL answers 28000, "SCRAM
  channel binding negotiation error"): closed, but late and unnamed, and with -PLUS offered alone the answer named a
  mechanism the server had not offered. The client now refuses by name, before any SASL answer; the flag `n`, which a
  server accepts, would let whoever answers the TLS handshake relay the exchange unbound. libpq fails the same link
  (18.7 and 14.25, run against the same certificate: "could not determine server certificate signature algorithm"). The
  Ed25519 cause needs nobody in the way. An Ed25519 signature has no digest of its own: RFC 5929 section 4.1 defines no
  end-point hash for it, PostgreSQL and libpq compute none, and qb-io now gives none (qb's CHANGELOG); PostgreSQL offers
  -PLUS on every TLS link. Over TLS, a server that presents an Ed25519 certificate can therefore not be authenticated
  with SCRAM by this client under the default `channel_binding` -- and never could: through 3.3.0 the client bound
  there, with a SHA-256 of the certificate
  that the server does not compute (read in 3.3.0's lines), and PostgreSQL ended that authentication with a FATAL of its
  own, XX000 "could not find digest for NID UNDEF" (run against PostgreSQL 18.7 presenting an Ed25519 certificate, with
  the client as it was before this change, whose hash for that certificate is 3.3.0's). The client now refuses before
  any SASL answer, in the words above. libpq fails that server by default with the server's own words, and connects to
  it over TLS with `channel_binding=disable` (18.7, run); qbm-pgsql has it since this release (`channel_binding`, ###
  Added). The bound is unchanged, and is
  not this entry's to move: on a link whose certificate is not verified the same party can ask for a cleartext or an MD5
  password instead, which the client answers on any link unless `require_auth` or `channel_binding =
  channel_binding_mode::require` forbids it (### Added) -- one row of the SCRAM table fails closed by name, an
  unverified link does not thereby resist an active party (`ssl_verify_mode::full` is what verifies the server). An
  authentication request once the startup is settled -- under the hook, on a ready session -- ends the link as a
  protocol violation (`protocol`), unanswered, never a refusal written over a session that goes on. 3.3.0 handled it
  whatever the state (read): a cleartext request had the password sent on the session, an MD5 one its digest, a SASL one
  began a new SCRAM exchange, an AuthenticationOk began the session again (after an exchange so begun and not verified,
  it wrote a refusal instead); a SASLContinue was answered when it extended the nonce of the connection's last SCRAM
  exchange -- the login's included -- and carried a valid iteration count, and ended the link otherwise (always, on a
  connection that never began one), as did a code it did not know; a SASLFinal that did not verify -- and, in a build
  without OpenSSL, any MD5 or SCRAM message -- wrote its refusal over `error()` of a session that went on. Once the link
  is ended as a protocol violation, `error()` reads the loss, `database disconnected`, as for bytes the protocol
  refuses. A ready link lost under a query callback that runs the loop itself (its drain waits for the callback's
  return) left `error()` as it was; it reads the loss. A `disconnect()` before AuthenticationOk reads `database
  disconnected by client`, as after it, where it read `unknown error`; so does a `disconnect()` made from a completion
  callback -- the error callback of a query the server failed or the client refused, a success callback after an earlier
  query failed --, where `error()` kept that query's error. The error such a callback was handed stays its own through
  that: the client's own refusal and the fluent `.error()` of the connection handed their callback `error()` itself, by
  reference: whatever wrote `error()` under the callback (a statement it submitted again after its `disconnect()`,
  refused) changed the callback's own argument, and a `what()` taken before pointed at released storage; both hand a
  copy. The rule, one for every caller: ending a ready session or a handshake, `disconnect()` leaves `error()` reading
  `database disconnected by client` once its teardown and its drain are over -- whatever a failure callback of the work
  it drains writes after the client's end: a query that callback submits again is refused on the handle now down, and a
  fluent `.then()` that disconnects and then throws has what it threw written up to the connection, and `error()` and
  `on_disconnected` read those (`connection is not established; query rejected (the handle is disconnected)`) --, unless
  the server's error had already ended the session (a FATAL read, a LISTEN replay it failed): that error stays, the
  server having ended the session first, through the drain as well; with no session to end -- the connection already
  `down`, a run between two attempts -- `error()` keeps what it holds; and ending an attempt whose transport is still
  being made -- TCP, and for a secure database the SSLRequest and the TLS handshake --, which holds no error of its own
  yet, it reads `database disconnected by client` too, where the connection went `down(user)` reading `unknown error` --
  or, on a connection an earlier `connect()` had failed on, that earlier failure: `error()` is not reset when a
  `connect()` begins (a failure callback of a lost link that connects runs before `on_disconnected`, which reads the
  loss there), so the connection knows instead that the `connect()` it began has no error of its own until one of its
  attempts ends or installs its link. A `disconnect()` also names its cause before it fails anything. Made outside a
  callback, it fails the query in flight and the queued work with the link still open, and drops the link after: a link
  the peer closed under one of those failure callbacks was read as the peer's -- `on_disconnected(peer)`,
  `down_reason()` `peer`, and, a policy being armed, a reconnection run after a `disconnect()`; a `connect()` begun in
  such a callback was undone by that loss. And the loss path has the last word the client's end has: once a lost link's
  own drain is over -- the one its teardown runs, or the one a callback's return runs --, `error()`, `on_disconnected`
  and `on_down` read the loss, the server's error that had ended the session or else `database disconnected`, where a
  failure callback that submits again left them reading its refused push (`connection is not established; query rejected
  (the handle is disconnected)`); not once something else has written `error()`: an attempt that ended -- of a
  `connect()` such a callback began, of the reconnection run --, that run's last words. One rule underlies both:
  `error()` of a connection is written by the connection's own events -- a query's failure the server or the client
  reported, a loss, a `disconnect()`, an attempt's end, a run's end --, and of what a callback does only its `connect()`
  and `disconnect()` count. What a callback's own pushes (refused once the handle is down) or throws wrote there is
  undone at a session's end: before each callback of its drain -- a drained query's, and a fluent node's, whose
  `.error()` chained on the connection is handed `error()` (one chained inside a block is handed the block's last error
  -- the drain's, which the node the drain fails now carries, unless a callback of that block wrote over it since: 3.3.0
  handed it `unknown error`) --, when the drain is over, before a hook is told and when it has returned (a hook is a
  callback too, and `on_down` the last one told) -- unless the hook destroyed the connection: nothing of it is read
  again then --, and where the connection reads `error()` to decide; a teardown that runs after a `connect()` began
  writes nothing, whatever ended the old link. An ERROR the server sends once the session is over, with no query in
  flight -- the answer to a query a `disconnect()` already failed, read under a drained callback that runs the loop --
  is not the connection's word: logged, nothing written (it replaced `database disconnected by client` in `error()`,
  `on_disconnected` and `on_down`; 3.3.0 wrote it there too, read). Which hooks may destroy their connection is now
  stated (3.3.0 said nothing): `on_retry`, `on_connected`, and `on_down` ending a `connect()`, a `connect_with_retry()`
  or a run that did not reach `ready` -- and only when no callback of this connection is on the stack under them (a
  drained or completion callback that runs the loop resumes the coroutine that tells them: destroyed there, the
  connection is freed under that callback). A hook
  that destroys its connection destroys its own closure (`on_connected`, `on_down` are the connection's; `on_retry`'s is
  the run's copy): nothing it captured may be touched after. Every other callback and hook must not destroy the
  connection, as a completion callback must not -- `on_disconnected`, `on_down` told at a link's loss or by a
  `disconnect()`, `on_notice`, `on_query_complete`, the handshake hook, a notify consumer's `on_notify`, `on_gap`,
  `on_notify_dropped` and `on_pg_notify_*`: qb-io's dispatch, or the connection, reads the object after them
  (as in 3.3.0). The way through: defer the destruction past the callback (`qb::io::async::defer()`), and let nothing
  run the loop until every callback and hook of this connection on the stack has returned -- the drain, the teardown and
  its hooks included: a loop run by any of them, not only by the callback that deferred it, runs the destruction under
  them. `disconnect()` puts the word back only where it ends something: on a connection that is idle or `down`, a
  refused query whose error callback calls it still reports its refusal to its statement. An `await()` follows the one
  rule the entry on `await()` and `error()` below states.
  `detail::drained_query_observer`, the observer `fail_all_pending()` takes, gained a virtual hook per drained node,
  its default empty. So a spent run's words and the error of a `connect()` awaited under a callback are no longer
  replaced by the refused push of the drain that callback's return runs, and what a client's end left queued is told
  `database disconnected by client` whatever was lost under the callback (it was told `database disconnected`, and the
  hooks of that window read a refused push). On a live session what a fluent callback threw stays in `error()`: it is
  that block's failure, which `await()` reports. And a run that spends its policy (`connect_with_retry()`, an armed
  reconnection run) ended with the bare words `reconnection attempts exhausted`, the last attempt's error replaced, so a
  run against a role at its connection limit could not say why: it now ends `reconnection attempts exhausted -- the last
  attempt: <that error>`, with ` (SQLSTATE <code>)` when the server sent it -- the words first, an error the client
  raised (no SQLSTATE of its own, no server fields) and `down_reason()` `retries_exhausted` as before; the words alone
  for `connect_with_retry()` of zero
  attempts, which makes none; an ARMED run of zero attempts after a ready link's loss says why the session ended,
  `reconnection attempts exhausted -- the policy allows none; the session ended with: <that error>`. 53300 and 57P03
  stay one more attempt. Red first against a cluster of the job's own (role `test`, `CONNECTION LIMIT 1`): a second
  connection read `peer: database disconnected`, it reads `too many connections for role "test"`, SQLSTATE 53300.
  `qbm-pgsql-test-system-startup-error` holds it with a fake backend that plays the server one scripted connection after
  another: AuthenticationOk then the FATAL 53300; the FATAL 57P03 alone (before authentication: the control); the FATAL
  28P01 (down with `handshake_refused`); a hook that goes on after its query's 42P01, its next query in flight when the
  link is lost (`database disconnected`); a hook's query answered by a FATAL (57P01, kept); a hook whose only query is
  answered FATAL and which returns true -- the backend closing the link or holding it -- (one more attempt, never
  ready), the same returning its reply's verdict (never a refusal), a run of two such attempts (the FATAL carried); a
  replay answered by a FATAL (kept, and carried), a replay answered then a FATAL in the same read (the attempt over);
  `connect_with_retry()` of two attempts each failed by the 53300 (the run's error names it), of two closed before any
  answer (the loss), of the 53300 then a link lost under the hook (the loss, never the first attempt's FATAL), of zero
  attempts after an earlier 53300 (the words alone); a link closed before any answer, bytes the protocol refuses, a
  GSSAPI request (one startup, a refusal), a SASL mechanism it does not implement, a SCRAM nonce that does not extend
  its own; a run whose LISTEN replay the server fails (25006) in each attempt (each attempt's error is the replay's, and
  the run's carries it); a ready link lost with a query in flight after a query the server failed (`database
  disconnected`); a ready session the server ends with 57P05 unprompted, and with 57P01 answering the query in flight
  (kept in `on_disconnected` and once down); a FATAL a peer went on after (the loss); the startup's ReadyForQuery and a
  FATAL in one read, the link closed or held (never ready), a hook never run over it, a run of two such attempts (the
  FATAL carried); a ready session's 57P05 then a root `await()` before the loss (the FATAL kept, in the status too); a
  ready link lost under a query callback that runs the loop (the loss); SCRAM-SHA-256-PLUS alone on a cleartext link (a
  refusal); a build without OpenSSL naming the SASL list; an authentication request on a ready session and under the
  hook (`protocol`); an armed run of zero attempts (why the session ended); a `disconnect()` before AuthenticationOk
  ("by client"); a `disconnect()` from the error callback of a query the server failed (42P01) and of the client's own
  refusal, and from a success callback after a failed query ("by client", where `error()` kept the query's error); a
  `disconnect()` after a ready session's 57P05 was read, and from the error callback of the query a 57P01 answered (the
  FATAL kept, `down_reason()` `user`), and on a connection already down (the loss kept); on a TLS link whose server
  certificate gives no end-point hash -- made in the test, its signature algorithm rewritten to one whose digest cannot
  be computed, the premise asserted: a peer certificate, an empty hash --, -PLUS offered with SCRAM-SHA-256 and alone,
  on a transport the test negotiated and on the client's own default link (the refusal, where it sent `y`), and behind
  an Ed25519 certificate made in the test (the refusal, where it bound with a hash no server shares); and the rows
  around it on the wire: `p=tls-server-end-point` on a link that gives the hash, `y` where the server offers no -PLUS,
  `n` on a cleartext link; a `disconnect()` whose drained failure callback submits again -- made from an error callback
  of the read dispatch, and outside any callback -- and one made from a fluent `.then()` that then throws ("by client",
  where `error()` read the refused push or what was thrown); the same drain after the server's FATAL was read under a
  callback (the FATAL kept); a `disconnect()` while a secure database's TLS negotiation is pending ("by client", where
  it read `unknown error`, and where it read the failure of an earlier `connect()` to a port nobody listens on), between
  two attempts of a run (the last attempt's error kept, that of an attempt the server failed and that of one that never
  had a link), from a fluent `.then()` and `.error()` callback and from the handshake hook once its query was answered
  ("by client"), and from the hook after a FATAL answered its query (the FATAL kept). A link the peer closes under a
  failure callback of a `disconnect()` made outside a callback (`user`, no run, where it read `peer` and a run started),
  a `connect()` begun under that callback and one begun under a drained callback of it (each comes up when the
  `disconnect()` is over); a lost link whose drained failure callback submits again, after the server's FATAL and under
  a callback that runs the loop (the FATAL, the loss, where `error()` read the refused push), and one whose drained
  callback connects (that `connect()`'s error: a pin).

- **A link is no longer installed over the one a callback has just ended (Huly QB-1278).** A query's callback runs
  inside the read dispatch of the connection's own link. `disconnect()` called there cannot tear that link down under
  the callback: its teardown -- the failure of what was queued, `on_disconnected` -- runs when the callback returns.
  A `connect()` begun in the same callback opens its transport from the loop; when the callback then ran the loop
  itself (a synchronous wait on other work), that transport completed under it and the link was installed there --
  the buffers, the protocol and the io state reset under the dispatch that was still reading them: the heap
  corrupted in a release build (a segmentation fault, or the allocator's `double free or corruption`), and
  `io::start() while a disconnect() is pending` in a build with assertions. The same
  held for a transport handed over (`connect(dsn, raw_io)`), and for a link the server closed, when an error
  callback or the `on_disconnected` hook connected again and ran the loop: the new link was installed inside the
  teardown of the old one. Now no link is installed while the last link's teardown is owed or running: an attempt or
  an adoption that finds one waits for its end (`on(event::dispose&&)`), then looks again at who owns the
  connection. The wait ends when the callback on the stack returns, and is bounded by the attempt's own deadline,
  `connect_timeout` (Huly QB-1283, the entry below): a callback that waits synchronously for the connection it has
  just asked for gets `false` at that deadline, and never sees it come up. That deadline is the attempt's, and an
  attempt has three stages each bounded by it -- the transport, this wait, the handshake --, the wait's counted from the
  moment the transport is made: a callback that waits gets `false` after the transport's time and one deadline more, not
  one deadline after its call. An expired wait ends as an attempt that failed: `down` with `down_reason::peer` for a
  plain `connect()` or an adoption (the peer was reached; what held the link was the client's own callback), one more
  attempt for a run -- `on_retry`, the back-off, and at the end `reconnection attempts exhausted -- the last attempt:
  connection timeout: ...`. An attempt that waits holds a transport already made (TCP, and TLS for a secure database)
  idle for up to that deadline; a server may close it meanwhile (PostgreSQL's `authentication_timeout`), and the attempt
  then fails as a lost link. `prepare_reconnect()` follows the same rule: called from a query callback after its
  `disconnect()`, it emptied the buffer the dispatch on the stack was reading, closed the descriptor under its watcher
  and zeroed the reason its teardown was owed for (a build with assertions stopped there: `io::reset_io_state() while a
  disconnect() is pending`); it now does nothing while that teardown is owed or running -- the teardown releases the
  descriptor itself. And it ran whole where no teardown was owed any more: under a completion callback whose
  `disconnect()` had completed its teardown in the call (the client's own refusal, called back from `execute()`), and
  under a failure callback of a `disconnect()` made outside a callback, where the link is still installed -- `error()`
  reset under the callback, the queue's state rewritten under the frames that read it, the transport of a link whose
  watcher is started closed. It does nothing under any completion callback of the connection, nor while a link is
  installed (Huly QB-1283; two cases, both reading `unknown error` under the callback before).
- **No link is installed, and no session started, while a completion callback of the connection runs: a `connect()`
  awaited under one freed that callback's owner under it -- a use-after-free, the same in 3.3.0 (Huly QB-1283).** The
  client's own refusal of a statement it does not know -- `execute(name, params, ...)` of a name never prepared -- is
  called back from `execute()` itself, outside the read dispatch, so a `disconnect()` made there completes the
  teardown inside the call and nothing was owed any more: a `connect()` awaited under that callback
  (`run_sync(db.connect(dsn))`, or a spawn and a loop run) installed its link at once, the new session's first
  ReadyForQuery advanced the queue, and the Transaction that owns the callback -- still the front of the queue until
  the callback returns -- was popped and destroyed. AddressSanitizer reports a heap-use-after-free, read in the
  callback's own closure; the same report on the released 3.3.0, run against its sources. Three more shapes reach
  the same gate, each run on the code as it was: with no `disconnect()` at all, the callback runs the loop, the link
  is lost under it and a reconnection policy is armed -- the run's first attempt installed its link under the callback
  (the same report); `disconnect()` outside any callback with a query in flight fails that query before it drops the
  link, so the query's error callback ran with the old link still installed, and a `connect()` awaited there installed
  a link over it (the same report); and awaited under the failure callback of a query queued behind it, the link it
  installed was the one `disconnect()` then dropped -- `state()` reading `ready` with no link. The rule of QB-1278 is
  extended to every such callback, whoever called it: an attempt or an adoption (`connect(dsn, raw_io)`) installs no
  link while a completion callback of the connection is on the stack -- a query's success or error callback, a fluent
  `.then()` / `.error()`, the failure callback of a query a `disconnect()` or a lost link drains --, nor while the last
  link's teardown is owed or running. It waits, is resumed by the callback's return once the drain that return runs is
  done, and looks again at who owns the connection. The wait is bounded by the attempt's
  own deadline (`connect_timeout`): past it the attempt fails, no StartupMessage sent, `error()` reading `connection
  timeout: a completion callback of this connection had not returned at the attempt's deadline`, or `connection
  timeout: the last link's teardown was not over at the attempt's deadline`. So a callback may BEGIN a `connect()`
  (spawn it: it completes once the callback has returned), and one that AWAITS it to its end gets `false` at that
  deadline -- never a link under itself, never a hang. Two more barriers, for what that wait cannot hold. The queue
  does not advance under a completion callback: a ReadyForQuery no query asked for (not PostgreSQL), read while such
  a callback runs the loop, popped the callback's owner with no new link at all (the same heap-use-after-free), sent
  the query queued behind it under the callback, and under a `.then()` run from its own call dropped that query unsent
  and uncalled -- the front of an empty queue when there was none (a container-overflow report). And `disconnect()`
  outside any callback reset its current command only after its drain, the link still open: the answer the server
  had already sent to the query in flight, read while a drained callback ran the loop, was handed to that query's
  destroyed Transaction (a heap-use-after-free in the CommandComplete handler); it is reset before the drain. The
  second and third are read the same in 3.3.0's lines, not run there. A fourth thing the bound brings to light, and
  that the transport's failure already reached: an attempt that fails before the teardown of the link its callback
  ended -- a `connect()` begun in a query callback of the read dispatch after its `disconnect()`, to a port nobody
  listens on -- named its own cause where that teardown reads the link's, so the
  client's end was told as the peer's: `on_disconnected(peer)`, and with a reconnection policy armed a run started
  after a `disconnect()`. The teardown reads the cause its link was dropped with. Where the rule stops: the error
  callback of a query refused at once because the connection is not ready runs from the call that submitted it, with
  nothing of the connection under it, and a `connect()` awaited there goes through, as before.
  `qbm-pgsql-test-system-startup-error` holds the entry with fourteen cases against scripted backends: eight hold it
  through an AddressSanitizer report, five through what they expect, and one holds where the rule stops.
- **A run superseded while it waits between two attempts, and an attempt superseded while its transport is being
  made, answer at once (Huly QB-1283).** Between two attempts a run -- `connect_with_retry()`, an armed reconnection run
  -- sleeps the policy's back-off. A `disconnect()` made there left the connection `down` with `down_reason::user` at
  once, and the run asleep: the coroutine that awaits `connect_with_retry()` was resumed with `false` only when the
  back-off was over, up to the policy's `max_delay` after the connection had gone down, and the coroutine of a
  reconnection run stayed parked as long -- after a `disconnect()` as after the connection's destruction. It was late,
  not wrong: when it woke it made no attempt and touched nothing. What supersedes the run now ends that wait, and the
  run answers `false` at the caller's next loop pass. The delays, `on_retry` and the order of the hooks are unchanged,
  and a run that is not superseded allocates nothing more: the wait is qb-io's `sleep()` as before, held in the run's
  frame, which the connection lets go through qb-io's `timer_awaiter::wake()`. A thread that tracks its suspensions
  reads `pgsql back-off` for a run parked there in qb's `CoroutineScheduler::dump()`, where 3.3.0's run read `sleep`
  as any sleep of the program does (`ADumpSaysARunBetweenTwoAttemptsWaitsOnItsBackOff`).
  `tests/system/connection/startup-error.cpp` holds it with four cases, the back-off 10 s in three of them: a
  `disconnect()` between two attempts of `connect_with_retry()` (answered at the next pass, where it waited the 10 s)
  and of a reconnection run (no coroutine left parked, where one stayed for the back-off; `is_reconnecting()` false at
  once and no later attempt, which both held before), a connection destroyed there (the awaiting coroutine answered at
  the next pass), and, a pin, a run whose awaiting coroutine is destroyed while it waits (a `disconnect()` after it
  resumes nothing). The same for the transport: a `disconnect()` made while an attempt's transport was being made --
  TCP, and for a secure database the SSLRequest and the TLS handshake -- left the connection `down` at once and the
  awaiting `connect()` unanswered until the connector reported: when the peer answered or closed, at `connect_timeout`
  when it did neither. The connection's destruction there kept the attempt's coroutine as long. The transport wait is
  let go the same way: `connect()` answers `false` at the caller's next loop pass, and the connector's later report
  finds the attempt gone and closes its socket. Two cases hold it: their backend holds its end until the case releases
  it, and they assert the answer at the next pass.
- **An error callback that throws no longer stops the queue, nor leaves a session half ended (Huly QB-1283).** The
  client refuses a query it cannot send -- an unknown prepared statement -- from `execute()` itself, by calling its
  error callback. A callback that threw left the queue stopped on a live session: every later query waited for a
  ReadyForQuery that no query had asked for, and was never sent. The queue now goes on as if the callback had returned,
  and the exception reaches the caller of `execute()` as before. `tests/system/connection/startup-error.cpp` holds it: a
  refusal whose callback throws, then a query, answered (it was not sent: its backend gave up waiting for it). That
  holds for a caller that is not a handler of the connection's read dispatch. Under one -- the unknown statement queued
  behind a query in flight and refused when that query's answer is read, or an `execute()` made in `on_notify` or
  `on_notice` -- nothing more is sent from there: the exception leaves at once, the session left ready to send. Where
  the exception reaches qb-io, which ends a connection whose handler throws, the link's loss
  fails the queue; a handler that contains it (`on_notify`, `on_notice`) returns to a session that goes on, and what
  was queued behind the refusal leaves then, in order -- in 3.3.0 a refusal whose callback threw left the session unable
  to send, for good, there as from `execute()`. That step is the library's: a refusal reached in it whose callback
  throws too is contained and logged, and the queue goes on, whichever callback of the chain threw first; any other
  exception leaves `on(message)` as from a handler. And the error callback of the query IN FLIGHT that throws no longer
  leaves the connection half ended. `disconnect()` made outside a callback fails that query first: its exception left
  through `disconnect()` before the drain, the last word and the drop -- the link stayed installed, the queued work was
  neither failed nor sent, no hook was told, and the next `connect()` sent the old queue on the new session; a link's
  loss does the same, and the exception left before the drain, the hooks and the decision -- no hook, no run,
  `reconnecting` for ever with a policy armed. Both go on as if the callback had returned: `disconnect()` completes and
  throws the exception again last, the loss contains it and logs it. These two are read the same in 3.3.0's lines (not
  run there). Six cases hold the entry.
- **A session's end tells every statement whatever allocation is refused meanwhile (Huly QB-1283).** Between a session's
  end and the last of its statements told, the client allocated: the text it tells, the name of a setting, on libstdc++
  the two blocks of each empty queue the drain moves the work into. Refused there, `std::bad_alloc` left `disconnect()`,
  or the loop's handler, with nobody told, and the connection's next session sent the statements queued on the one before;
  under a completion callback the process ended. 3.3.0 allocates at the same places. Now the two texts are made with the
  process's first connection, the two settings are kept as the server reports them, an error whose copy is refused keeps
  its message, its SQLSTATE and the server's fields, and where the drain cannot make its queues it tells the statements
  where they stand -- an `await()` made under one of those callbacks is then refused while any is left. Case
  (`tests/system/connection/startup-error.cpp`):
  `WhateverAllocationASessionsEndIsRefusedItsStatementsAreToldAndNoneIsSentLater`, which refuses each in turn.
- **A transaction begins in the mode it was asked for, or does not begin (Huly QB-1284).** The text of a `transaction_mode`
  was made by a `std::ostream`, which keeps a refused allocation to itself and gives the text it has: with MSVC's library
  a `BEGIN` asked SERIALIZABLE, READ ONLY was then sent bare, and the block ran READ COMMITTED, READ WRITE with nothing to
  say so; with the others it was cut short, which the server refuses. The refusal now goes to the caller of `begin()` or
  `with_transaction()`, in place of the statement. The alias a connection string gives itself is made the same way.
  Case: `BeginTextAllocFailure.ATransactionModeIsWholeOrRefused`.
- **The PostgreSQL framer ends the link if it cannot keep a message (Huly QB-1284).** Refusal used to stop
  the process, in 3.3.0 too. Now the statement in flight and the statements behind it hear `database disconnected`.
  `AMessageThereIsNoMemoryForEndsTheLink` in `tests/system/connection/startup-error.cpp` checks all three callbacks.
- **Block and savepoint cleanup reports allocation failures (Huly QB-1284).** If the client cannot build its closing
  command it tells the owner before the link ends. A rollback reply uses text prepared in advance. When a failed
  block still has statements waiting, the closing node tells them at its turn. The connection reserves space for
  its own error when constructed. The `ROLLBACK` of an abandoned block has no owner to tell: refused its memory, the link
  ends in its place, and the server ends the block with it, where what was begun next would have run in that block and
  never been committed (`AnAbandonedBlockWhoseEndCannotBeQueuedHoldsNoStream`).
- **A statement reports a failed result copy to its awaiting coroutine (Huly QB-1284).** The answer
  was off the connection's queue, and what tells it to the coroutine asked for memory: a copy of the error's texts, an
  empty result set for a unit's BEGIN. Refused there, nobody told that coroutine, which waited for ever, the statements
  behind it answered. 3.3.0 reads the same (not run there). A server's error handed on keeps its message, its SQLSTATE
  and its fields whatever is refused; the rows, the count of the rows changed, the prepared query are still copied, and a
  copy refused is the statement's failure, `std::bad_alloc` its text; an answer that brings none of these -- a BEGIN, a
  COMMIT, a SAVEPOINT, a NOTIFY -- needs no copy of a result, so that a COMMIT accepted is never told as a failure. A
  default-constructed `resultset` allocates nothing either.
  Case (`tests/system/connection/startup-error.cpp`):
  `AnAnsweredStatementResumesItsCoroutineOnceWhateverIsRefused` covers simple and prepared statements, file calls,
  COPY, block and savepoint commands, notifications and streams. The `KeepsTheStatementsAnswer` cases exercise the
  handshake handle, COPY sources and sinks, and the reply to a statement cancelled by `cancel()` or `cancel_async()`.
- **An error made at namespace scope has its SQLSTATE (Huly QB-1284).** An `error::client_error`, or any `db_error` given a
  code, looked its code up in a table the module makes as it loads. Made by a program before that table was, `sqlstate`
  read `unknown_code` with libstdc++, and the process ended on an invalid read with MSVC. The table is a constant now.
  Case: `ModuleSurface.AnErrorMadeAtNamespaceScopeHasItsSqlstate`.
- **A reply of success makes no error (Huly QB-1284).** Each `Reply` made an error of its own, the text `unknown error`,
  a success too: on Linux and macOS that is an allocation for every answer, and one refused was lost between the answer
  and the coroutine, which waited for ever. The `error()` of a success is one object every reply shares, with that text.
- **A `begin()` or a `savepoint()` that throws leaves nothing of its block (Huly QB-1283).** The two commands of a block,
  the one that opens it and the one that ends it, were queued one after the other. An allocation refused in the call left
  the closing command to nobody, or the opening one queued and naming a closing one already destroyed; one refused as the
  BEGIN's message was made left that BEGIN queued with no end, and the session waiting for an answer nobody owed it; one
  refused as a command was built, any call's, ended the process, its constructor `noexcept`. 3.3.0 reads the same (not run
  there). The two are queued as one before anything is sent: the call that throws leaves the queue as it was and none of
  its callbacks alive, and the session takes the next call; and what the callback of an earlier statement, refused in that
  call, queues goes behind the block, no longer into it. The connection's output buffer is qb-io's: where it has
  to grow and cannot, the process ends, as before. Three cases of `tests/system/connection/startup-error.cpp` hold it,
  two of which refuse each allocation in turn.
- **A call that throws leaves the session as it was before the call (Huly QB-1283).** An `execute()` or a `prepare()` whose
  message was refused its memory threw `std::bad_alloc` with its statement queued and taken for sent: the session waited
  for an answer nobody owed it, and sent nothing more. A `copy_in()` or a `copy_out()` refused before its statement left
  kept the connection's one COPY, every later one answered `another COPY is active on this connection`. A `prepare()` on a
  full cache had already evicted another statement, and a `.then()` the queue could not grow for ran its callback all the
  same. In 3.3.0 too. Now a call that throws -- any that queues something, awaited or not -- has queued nothing, holds
  nothing of the connection and has evicted no prepared statement, and none of its callbacks is called; a
  `prepared_cache_capacity()` that throws has evicted nothing. What the error callback of a statement refused in the call
  had queued is tried again. A repeated refusal is reported with the shared allocation error. File errors other than
  memory are synchronous in callback forms. They call `on_error` during the call, then throw the same `query_error`.
- **The handshake hook is ended by what ends its attempt (Huly QB-1283).** The handshake awaited its hook, and nothing
  but the hook's return ended that wait: a hook that waits on anything but its own session -- a timer, another
  connection, an actor's answer -- outlived the attempt's deadline (which drops the link), a `disconnect()` and the
  connection's destruction; `connect()` was unanswered and `state()` read `handshaking` on a link long gone until it
  returned, where the header said the deadline covers the hook. The hook now runs in a coroutine of its own, and what
  ends its attempt -- the loss of its link, at the deadline too; a `disconnect()`; the destruction -- ends the
  handshake's wait: a hook that has not returned by then is CANCELLED, its coroutine destroyed where it waits (what it
  had begun elsewhere is its own to undo, by the destructors of what its frame holds), and `connect()` answers at the
  caller's next loop pass. A hook that waited on a query of its own session is still resumed by that query's failure
  first, and goes on -- at a loss, at the deadline and at a `disconnect()` alike, held twice: the hook is let go after
  the work in flight was failed, and its end is deferred behind what was already queued. The hook belongs to the
  handshake that runs it: a run whose awaiting coroutine is destroyed takes its hook with it -- at once from outside any
  coroutine; from a drain (`with_deadline()`, `when_any()`) the hook lives until it can be destroyed --, and a hook that
  had not begun when its attempt ended is never started. The destruction is made from the loop, once no coroutine of
  the thread is executing -- a millisecond after the handshake went on, at the earliest --: a hook that something else
  had made ready by then runs until it next waits, and a hook that runs the loop from its own body, resumed inline by an
  actor's answer, is never destroyed under it. So a hook let go may still be alive, until it can be destroyed, while
  the next attempt's hook runs: two hooks of one connection at once, the first one's session refusing. qb-io answers
  "a coroutine of this thread is executing" for the thread's scheduler alone: a hook resumed by ANOTHER scheduler's
  drain that runs the loop from its body is destroyed under it -- keep a hook's frames on the thread's scheduler. A
  handshake without a hook pays nothing; with one, one allocation and one coroutine frame.
  And an adoption (`connect(dsn, raw_io)`) superseded before its coroutine first ran closes the transport it was given,
  which stayed open in the connection until the next adoption or the destructor. Two hooks alive at once is held by a
  case (a pin: the window as stated). Eight cases hold the entry: a
  sleeping hook ended by its attempt's deadline, by a `disconnect()`, by the destruction wherever it waits (a timer, a
  query of its own session, another connection); a superseded adoption; a run destroyed while its hook waits; a hook not
  yet begun when a `disconnect()` ends its attempt; a hook that awaits its own query at a `disconnect()`; a hook resumed
  inline that runs the loop from its body.
- **A new session starts with the connection's result true: the drain's failure belongs to the session that ended
  (Huly QB-1283).** A fluent `.then()` / `.error()` chained on the connection reads the connection's result (the
  parent's), which a failed statement sets false and only an `await()` set true again. Since 3.3.0 the drain of a
  lost session left it false: after a reconnection, or a `connect()` made again, every top-level `.then()` of the
  NEXT session was skipped and its `.error()` run, for queries that succeeded, until an `await()`. Each session now
  starts with it true, and with `error()` neutral, set when it becomes `ready` -- before the gap, the held notifications
  and `on_connected` --: a handshake hook's failed statement, or a push refused while the handshake ran, is the
  handshake's and does not carry into the session (3.3.0 carried both, read); the link's install sets no result, as in
  3.3.0. Within one live session nothing changes, as measured and documented now: once a statement failed, every later
  top-level `.then()` is skipped and its `.error()` run until an `await()` resets it. Cases: a reconnection without a
  hook or with `on_connected` queueing a statement, a `connect()` made again, a handshake hook's failed statement and a
  push refused during the handshake; with `on_connected` awaiting a statement (which reset the result in 3.3.0), and the
  live session's contract.
- **`await()` and `error()`: one rule (Huly QB-1283).** An `await()` -- on the connection or through a block -- reports
  in its `status` the failures of its own window: the first failure written on the awaiting node while it waits -- a
  statement's ERROR (recorded before its callback runs, on the statement and on every node it fails, up to the
  connection or to the first savepoint, which may recover it; a node below the connection keeps it in its `error()`),
  the error of a callback that threw, a session's end (the loss, a FATAL, the client's end, recorded as the connection
  says it, before any callback of the user runs, in every `await()` open on the connection, a block's too), a refusal --
  is recorded at that moment, the cause (3.3.0 reported the last one written), and nothing written later in the same
  loop turn (a callback's refused push, a new attempt's install, the next session's start, a nested `await()`) replaces
  it or turns it into a success; with nothing recorded, a failure found at entry that no `await()` reported yet -- nothing queued then, or written by the program's own call the `await()` is chained on --, its text the connection's word at that time -- or, when that word holds no cause (a throw
  leaves the connection none), the first cause that reached the connection since its result was last made true, which
  that `await()` reports once and every later failure replaces -- the root's kept cause lives exactly as long as the
  false result it explains: it is cleared where the root's result is made true, and nowhere else (`prepare_reconnect()`
  makes it true: a new attempt owes nothing of the old session, whose statements were each told their outcome; so does a
  session's `ready`; a reconnection run's new link resets `error()` and keeps the result, and the cause with it: the
  loss it follows is still owed to an `await()`, in its own words) (a failure written in the loop -- an earlier
  statement's ERROR, a session's end -- with work queued at entry is reported by no `await()`: the `await()` reports its
  own work, never an earlier operation's, and resets `error()` at its exit, as 3.3.0 did -- the statement it failed
  reports it when it goes: an `await()` opened between a statement's ERROR and its ReadyForQuery reports that ERROR; one
  written by the program's own call is reported by the `await()` chained on that call whatever is queued, next entry); else success -- never a success for a failure
  recorded on the awaiting node (a statement a savepoint recovered is none). The record is per node: an `await()`
  reports its node's outcome, and never changes the state of a node below the connection's root -- a block's result is
  its accumulated outcome, which its COMMIT or ROLLBACK, its fluent `.then()` / `.error()` and the queue read: a block
  that failed (its callback threw, a statement failed, a `.then()` chained in it threw) is rolled back, awaited or not.
  What it waits on may be destroyed while it waits -- the connection by a hook allowed to destroy it, a block's node by
  its own completion when the block is awaited outside its callbacks --: it then returns at once and reads nothing of it
  again, false with `the connection was destroyed while this await() waited`, or the block's outcome: the first failure
  of its subtree -- the failing statement's error, however deep, recorded on every node it fails --, else success: its
  statements' outcome, not its COMMIT's, which an `await()` on the connection reports (a ROLLBACK with the block's
  cause); and no rows (they are its callbacks'). Such a block's `await()` returns when the block's node completes, its
  COMMIT or ROLLBACK still queued; an `await()` on the connection waits for those too (`db.begin(...).then()`). The
  block reference -- the `Transaction &` its callback is handed -- is valid until the block completes: using or awaiting
  it after is a dangling reference -- a block or a savepoint that has failed (a statement of it, a callback of it that
  threw, a `.then()` chained in it that threw) stays valid until its ROLLBACK / ROLLBACK TO is answered. Every statement
  has ONE outcome: a block, a savepoint or a statement's callback whose result has gone false -- its callback threw, a
  statement it queued failed, a `.then()` chained on it threw: one rule for one event -- sends nothing more it queued,
  and each statement queued on it -- one its callback queued before it threw, one a failing statement's error callback
  queued, one queued after a failing one -- is told, a client error naming the block's failure (`not sent: the block it
  was queued in had failed -- ...`); a statement queued under a statement's callback after one that failed is told the
  same (`not sent: the statement it was queued under had failed -- ...`); a coroutine awaiting one is resumed with it.
  Each is a completed query: `on_query_complete` is told and `stats()` counts it. The text, which repeats the server's
  message, is made only where a statement hears it: one refused with nothing queued behind it costs the allocations it
  cost in 3.3.0 (case: `ATextNoStatementHearsIsNotMade`). What is queued on a failed block while
  it is kept is told when its ROLLBACK is answered, a second text (`not sent: the block it was queued in has ended,
  rolled back -- ...`; on a kept SAVEPOINT, whose ROLLBACK TO the block goes on after, `not sent: the savepoint it was
  queued in was rolled back -- ...`): after it the handle is gone. A statement that must run after a failure is queued
  on the
  CONNECTION (`db.execute(...)` from the error callback), never on the failed block's or the failed statement's handle;
  it runs after the block's ROLLBACK. A callback told "not sent" that queues again on the same failed handle is told
  again at once, for as long as it does (the module logs one warning past 1000 times). A database destroyed while a
  failed block is kept runs none of its callbacks, nor resumes a coroutine awaiting a statement queued on it. A session
  that ends while a failed block's ROLLBACK is in flight tells what was queued on that block the connection's word, as
  every other statement of that drain. A savepoint's `await()` likewise reports its own outcome: rolled back to -- its
  callback threw, a statement in it failed --, it reports why, and a fluent `.error()` chained in it runs and a
  `.then()` does not, though the enclosing block goes on and may commit; its error callback that throws is contained:
  the enclosing block is rolled back, the throw its cause, and the link goes on. A COMMIT, END or PREPARE TRANSACTION
  that PostgreSQL answers with ROLLBACK -- the transaction had failed -- is a FAILURE, SQLSTATE 25P02: the statement the
  query begins with, read past blanks, empty statements and comments (`co_await db.commit()`, `execute("COMMIT")` or
  `END`, a prepared COMMIT or END executed by name -- its SQL read from the statement cache --, a block's own COMMIT, a
  query stream's shared block); a string of several statements reports that first statement's answer -- what follows it
  in the string ran after it, a later ROLLBACK, ROLLBACK TO or ABORT included. An inline `query("COMMIT", args...)`
  commits a good transaction; in a failed one PostgreSQL refuses it at Bind with its own 25P02, which does NOT end the
  transaction: the block is still open and failed. The transaction status is known at the answer for a statement that
  RAN and is its string's first: BEGIN and START TRANSACTION start the block, the statement that ends it ends it
  (`in_transaction()`), and an ERROR inside a block fails it (`in_failed_transaction()`). An ERROR that answers a
  statement which would end the block (COMMIT, END, ROLLBACK, ABORT, PREPARE TRANSACTION) is not guessed: one that ran
  ended the block, rolled back (a deferred constraint at COMMIT: `E:23503 | Z:I`), one that did not run left it open and
  failed (a syntax error in the COMMIT text: `E:42601 | Z:E`, PostgreSQL 18.7) -- the status stays as it was until the
  ReadyForQuery says which, and `last_transaction_failed()` is set there when the block ended; a later statement of a
  string is read at the ReadyForQuery too (an `INSERT ...; COMMIT` whose COMMIT fails reads failed and open until
  `Z:I`). `with_transaction` -- and a `query_stream`'s own block -- acts on ITS block, on the server's word. Its BEGIN
  arms a record of the block it opens (a BEGIN that finds a block open is refused, "connection already in a transaction
  block", and the body never runs); every decision after it is taken once each statement queued before has had its
  ReadyForQuery, on that record -- never on `in_transaction()` when the coroutine happens to run: a COMMIT that ran and
  failed leaves the session idle, and another unit of work may have begun a block of its own by then. When the body
  returns: the block open and sound, COMMIT; open and failed, ROLLBACK and 25P02; ended by the body with a COMMIT, a
  ROLLBACK or a PREPARE TRANSACTION the server accepted, nothing is sent and the body's value is the success --
  "success" means the body returned and its block did not end against it --; ended against the statement meant to end it
  (an ERROR, a COMMIT answered ROLLBACK), the failure with the server's error, nothing sent; ended by the end of the
  session, the failure. Its own COMMIT failed: the status of that COMMIT's ReadyForQuery decides -- `E`, the block left
  open and failed, ROLLBACK; `I`, the server ended the block, nothing is sent. Its waits are the connection's, ended as
  every statement's wait is: by the answer, by the link's loss, or by the caller's own deadline (`with_deadline()`),
  which destroys the wrapper. A wrapper whose frame is destroyed leaves its block to the rule of an abandoned block
  (Fixed). A server that holds a ReadyForQuery
  holds the wrapper as it holds any statement; once the answer comes, the connection ends the block by that rule and the
  next `with_transaction` runs (Huly QB-1283). On the connection it then leaves `error()` and the result: made from the
  connection's
  own drain, or from one of its hooks or callbacks while it is not `ready` (a session that ended, or one not begun yet),
  as it found them; if a session -- a live link, from AuthenticationOk, lost or ended by the client -- ended while it
  waited, `error()` is the connection's word at return (the loss, the FATAL, the client's end -- or, once a new
  attempt's link is installed, that attempt's: nothing yet, `unknown error`); if a session began while it waited,
  `error()` as the connection left it, neutral at `ready`; made while the connection is not `ready`, `error()` and the
  word kept beside it as found -- the connection's last word, which `disconnect()` and every "once down" reading read;
  otherwise both reset, as 3.3.0 did. Outside the first case the result is reset: a failure is reported once -- the
  `status`, what failed in its window or was found unreported with nothing queued; `error()`, the connection's last
  word; a word put back (`disconnect()` between two attempts) keeps its reported mark. Under a completion callback of
  the connection, or a handler of its read dispatch (`on_notify`, `on_notice`), where nothing of the connection is sent
  or read until the handler returns, an `await()` that finds work queued could never return: it is refused at once, its
  `status` saying why, and cancels nothing -- the work stays queued and runs (under a read-dispatch handler it was
  already sent): do not submit it again. On the connection during a handshake, an `await()` waits for the handshake's
  own statements (the LISTEN replay, the hook's) and reports them. A session begins at `ready`, with the result true and
  `error()` neutral, whatever its handshake failed; the link's install sets no result, as in 3.3.0, so an `await()` with
  nothing queued made during a later handshake reports the earlier drain's failure if no `await()` reported it.
  `detail::Transaction::calling_back()` and `refuses_await()` are answered by the `Database`. The virtual functions
  that `detail::Transaction`, `detail::ISqlQuery` and `detail::drained_query_observer` gained since 3.3.0 each take a
  type 3.3.0 does not have (`detail::hook_key`, for most): a member of a class of the program derived from one of
  them, whatever its name, is never called in the library's place. Relative to
  3.3.0, whose `await()` read its status from the connection's shared `error()` and result when it returned, and reset
  both after every call -- the awaiting node's too, a block's: a commit on a failed transaction now reports the failure
  (3.3.0 answered ok: `co_await db.commit()` after a failed statement, and `with_transaction` whose body did not look at
  a failed Reply, PostgreSQL having rolled back and kept 0 rows, measured; a prepared COMMIT or END
  executed by name, measured here on PostgreSQL 18; a COMMIT behind a comment, an empty statement or a form feed, and
  PREPARE TRANSACTION, measured; a `with_transaction` body whose own commit was answered ROLLBACK,
  measured, where `with_transaction` then sent a COMMIT of its own to an idle session); every statement
  has one outcome (3.3.0 dropped one queued on a failed block, or under a statement's callback after one that failed,
  with neither callback, measured, and a coroutine awaiting it was never resumed, measured here); a
  callback that throws sends nothing it queued, at every level (3.3.0 sent its first statement after the throw -- a
  begin or a savepoint callback's, then rolled back, measured; a top-level statement's success
  callback's, measured); a statement a failed node refuses is a completed query, told to
  `on_query_complete` and counted by `stats()`; a callback told "not sent" that queues again on the same failed handle
  is told again (3.3.0 dropped the first retry untold); `prepare_reconnect()` begins a new attempt with nothing owed:
  the next `await()` reads ok (3.3.0 reported the old session's failure as FAILED `unknown error`, read); the
  transaction status is the server's word at a statement's ReadyForQuery but for a statement that ran and is its
  string's first (3.3.0 read it at the ReadyForQuery alone): an ERROR answering a statement that would end the block
  leaves it as it was until then, and START TRANSACTION starts a block as BEGIN does (`C:START TRANSACTION`, PostgreSQL
  18.7, measured); after a failed COMMIT, `with_transaction` and a stream's own block send ROLLBACK only
  when that COMMIT's ReadyForQuery left the block open (3.3.0, read, sent it after any failed COMMIT: after a COMMIT
  that ran and failed, that ROLLBACK ended the transaction another unit of work had begun on the connection, whose
  statements then ran alone while it was told "rolled back"); a body that ended its block itself is told how that block
  ended, and a block plain SQL opened after it is ended by what the unit answers (3.3.0 sent a COMMIT of its own after
  it and reported success, whatever that COMMIT met); a wrapper whose frame is destroyed while its
  block is open leaves no block open (3.3.0, read, left it open: every later
  `with_transaction` on the connection was refused); a savepoint's
  error callback that throws rolls the block back and the link goes on (3.3.0 ended the link, measured);
  a savepoint that was rolled back to reports why and runs its fluent `.error()`, not its `.then()` (3.3.0, awaited from
  main, read the freed savepoint, measured; not awaited, it ran the `.then()` and not the `.error()`,
  measured: `on_before_pop()` handed the enclosing block's result to the savepoint itself); a block that
  failed is never committed (3.3.0, its begin callback having thrown and the block awaited from main, sent COMMIT and
  then read the freed block, measured; awaited from main and not, the block's callback throwing, a
  statement failing or a `.then()` throwing, it is rolled back now -- 0 rows on PostgreSQL 18); the status carries the
  first failure of its window, recorded before the callback that hears it runs (3.3.0 read the last one written: of two
  statements failing in one window, the second, measured; a failing statement whose callback disconnects
  reports its ERROR in both, a block's statement awaited on the connection included); a callback that threw is the
  status's error on the connection as through a block (3.3.0 reported `unknown error` on the connection,
  measured); a statement a loss failed is never reported as a success -- a nested `await()` in the loss's turn (a
  coroutine's flush) made 3.3.0 report one (measured on v3.3.0); the status carries the loss, not the
  refusal of a statement the failed one's callback submitted (3.3.0 carried the refusal, measured); an
  `await()` pumping on a connection that `on_connected`, or `on_down` ending a `connect()`, destroys returns false, and
  one made through a block outside its callbacks returns the block's outcome (3.3.0 read the freed connection and the
  freed block: heap-use-after-free, measured); an `await()` under which the session ended leaves the
  connection's word (3.3.0 left `unknown error`, measured there -- as this one does once the next attempt's link is
  installed, over a Unix socket with a policy in the loss's own turn); one made in a drain or a hook of an ended session
  leaves the word the later callbacks and `on_down` read (3.3.0 dropped it, and reset the result the drain had set, so a
  `.then()` queued behind a fluent `.error()` that awaited ran); one made between two attempts leaves the last attempt's
  error, which a `disconnect()` there reads (3.3.0 lost it, read); one under a completion callback or a read-dispatch
  handler that finds work queued is refused (3.3.0 hung there: measured for a live session's success callback, the
  failure callback of the query in flight at a `disconnect()` and a success callback that disconnects then awaits; read
  for an `on_notify` that awaits); and a session's start resets `error()` as it does the result (3.3.0 reset neither at
  `ready`, read), an `await()` across it included. A statement failed since the last `await()` -- through a callback or
  the coroutine API -- is the connection's word until the next `await()` that resets it, as in 3.3.0. Cases in
  `tests/system/connection/startup-error.cpp`: a statement the loss failed is never reported as a success (a Unix socket
  with a reconnection policy, whose next link installs in the loss's turn; its TCP and no-policy twins); a nested
  `await()` in the loss's turn; a callback's refusal in the loss's turn; the connection destroyed by `on_connected` and
  by `on_down` under an `await()`; a block awaited outside its callbacks, and one whose statement fails; a failed block
  -- its callback throwing, a statement failing, a `.then()` throwing -- never committed, awaited from main and not (and
  on PostgreSQL in `tests/integration/transaction/transaction-advanced.cpp`); a block's status at the loss when a
  callback pushes on it; a failing statement whose callback disconnects, and two failures in one window; a callback that
  threw, on the connection and through a block; a savepoint whose callback threw, awaited and not; the cause up every
  node it fails (a block's statement whose callback disconnects, a statement one callback deep, a begin callback's
  throw, a fluent `.error()`); a statement queued on a failed block, by callback and by coroutine; no failure without
  its cause (an `await()` between an ERROR and its ReadyForQuery, `db.await()` after a failed block's); a savepoint's
  error callback that throws; a begin callback that throws sends nothing; a COMMIT answered ROLLBACK (and, on
  PostgreSQL, `commit()`, `with_transaction`, a prepared COMMIT and END); a prepared COMMIT or END on the fake backend;
  a query stream's shared block whose COMMIT is answered ROLLBACK; a found cause reported once, never to a later
  failure, never over error()'s, forgotten where the result is made true (a new session, `prepare_reconnect()`) and kept
  through a reconnection run's new link (the empty `await()` in its handshake hook reads `database disconnected`;
  the previous implementation reported `unknown error`); a statement queued on the
  connection after a failure, beside one queued on the failed handle; a kept block's statement at a session's end told
  the connection's word; an `await()` across the session's start; a loss reported once, then put back; a session ending
  under a top-level `await()` (the loss, a FATAL, a timer's `disconnect()`); an `await()` between two attempts; under a
  live and under an ended session's completion callback, and under `on_notify`; one in `on_connected` that finds work
  queued (not refused); one that finds nothing queued; the next empty `await()` and a later `.error()` after a failed
  one; a session's start after a hook's failed statement; and pins of a failure found at entry with and without work
  queued, `error()` before the next attempt's link, and a savepoint's recovery.
- **A database destroyed with queued work runs none of its callbacks, a fluent `.then()` included (Huly QB-1283).** A
  queued `.then()` of a live session ran its success callback from the destructor of its node, during `~Database`, on a
  connection half destroyed -- nothing had failed its parent --, against the contract stated where a database destroyed
  is not disconnected. The connection's root says it is being destroyed, and a fluent node runs nothing then. One case,
  red before.
- **A callback of a lost link that connects or disconnects owns the connection from then on (Huly QB-1278).**
  `on(disconnected)` read the lifecycle's epoch after the error callbacks of the work in flight had run, so what one
  of them had decided was not seen. With no reconnection policy, a `connect()` begun there was undone: the teardown
  went on to settle the connection `down`, which superseded the attempt, and the connect resolved `false`. With a
  policy armed, a `disconnect()` made there was overridden: the teardown went on and started a reconnection run,
  after `on_down(user)` had fired. The epoch is read before any callback runs, as its own comment said and as
  qbm-redis does: an error callback, like the `on_disconnected` hook, that connects or disconnects decides, and the
  loss decides nothing after it. One consequence to know: a loss whose callback connects again never settles `down`,
  so `on_down` does not fire for it, although `state()` read `down` inside that callback.
- **A `disconnect()` made by a callback of a lost link starts no run, whatever policy that callback arms (Huly
  QB-1278).** `disconnect()` is terminal: "no run starts, whatever the reconnection policy". On a connection the loss
  had already left `down` -- no policy armed when the link was lost -- it returned at once, having done nothing: a
  policy the same error callback or `on_disconnected` hook armed then started a reconnection run, and the connection
  came back by itself. `disconnect()` on a connection that is `down` now keeps it down until the next `connect()`,
  and ends the session there as it does from every other state: the listened channels are forgotten, and the next
  `connect()` replays no `LISTEN` and counts no reconnection (it kept both). The connection stays `down` with the
  reason the loss gave it.
  `tests/integration/connection/lifecycle-in-query-callback.cpp` holds the three entries: eleven cases against a
  live server, nine of them failing on the code as it was -- two with the heap corrupted, seven on what they expect.
- **A handshake frame destroyed while it waits no longer leaves its handle in the connection (Huly QB-1246).**
  `Database`'s startup and replay coroutines park on a slot the connection shares (`slot_awaiter`). The awaiter had
  no destructor: a frame destroyed while parked -- `reset_coro_scheduler()`, a `VirtualCore`'s teardown, the
  listener's destruction -- left its handle in the slot, `~Database` settled the slot and queued the freed frame,
  and the loop resumed freed memory (SIGSEGV in `CoroutineScheduler::run_ready()` with two databases mid-handshake;
  silent with one, by the luck of the frame pool). The awaiter takes its handle back out of the slot when it is
  destroyed. `qbm-pgsql-test-system-handshake-slot-teardown` holds it with one, two and four databases, no daemon
  needed.
- **A completion delivered after the thread's loop is destroyed is dropped (Huly QB-1246).** The five completions
  of the client (`pgsql.h`, `pg_awaiter.h`) resumed their coroutine through `coro_scheduler().schedule_resume()`;
  from the destructor of a `Database` with static storage that reached the destroyed listener. They go through
  `qb::io::async::resume_via_current()`: queued on the thread's current scheduler while the loop lives -- the rule
  of qb-io's own wakers; it was the thread's listener's scheduler, which is the same one on a core -- and dropped
  once it is gone (`qbm-pgsql-test-system-completion-after-loop`, a child process). Requires the qb of the same
  train.
- **`field_handler.h` compiles when it is the only include (Huly QB-1283).** It gave 11 errors, in 3.3.0 too: no header
  of the module includes it, so nothing told. `qb::pg::get<T>(field)`, `get(field, value)` and `convert_to(row, tuple)`
  convert as `field.as<T>()` does, and its second definition of `resultset::row::to()` is gone. The file is still kept
  out of the install, as since 3.0. The module's 25 other headers compile alone (clang, g++ 14).
- **`execute_file` and `prepare_file` send a file whole or not at all (Huly QB-1284).** An allocation refused, or a read
  that failed, while the file was copied into the statement was kept by the stream: the server ran the part that had been
  read, or an empty statement, and the reply told a success; so was a directory, under Linux and macOS. The file is read
  to its end, and what stops the reading before is an error: nothing is sent. A reading that fails is `Cannot read SQL
  file: <path>: <why>`, after `Error reading SQL file: ` in the callback forms. A refused allocation throws
  `std::bad_alloc` to the caller in both forms. Only a confirmed missing path gets `SQL file not found`. Other lookup
  failures leave the path to the open, which reports `Cannot open SQL file: <path>` if it fails.
- **An awaited call that throws as it starts unwinds its coroutine rightly under MSVC (Huly QB-1284).** An exception that
  leaves an `await_suspend` returning `void` makes `cl` (14.51, `/O1` and `/O2`) destroy objects of the awaiting coroutine
  declared after that `co_await`, which nothing had constructed: an allocation refused as a statement was queued ended in
  an access violation. Awaiters whose `await_suspend` may throw return `bool`.
- **A unit of work takes its frame from the frame pool under MSVC too (Huly QB-1284).** `cl` keeps in a coroutine's frame
  the temporaries of the functions it inlines there: `with_transaction`'s was 4,240 octets in 3.3.0, past the 4,096 the
  pool keeps, so each unit paid an aligned `operator new` and its delete. With `cl` 14.51 it is 1,920 octets for a body
  that answers nothing and 2,128 for one that answers 32.
- **A unit of work ends its block before it copies anything of an answer (Huly QB-1284).** The error of its failed COMMIT
  was copied first, its texts with it: memory refused there left the unit with the exception, and a block its body had
  opened by plain SQL (`COMMIT; BEGIN`) open on the connection, every later statement inside it. That error is moved, and
  the two that must be copied -- a `transaction_abort`'s, and the failure of a block the body ended itself -- are copied
  once nothing is left open or with what the copy throws kept until the ROLLBACK is answered. The unit then tells the
  COMMIT's own error.
- **A unit of work calls its own functions, whatever the body's namespace declares (Huly QB-1284).** A body whose class
  lived beside a function template named as one of the unit's was handed to it.

### Security

- **A connection string's `?ssl_verify=full` was not read by 3.3.0 (Huly QB-1283).** 3.3.0 read nothing after the
  `[database]` of a connection string: every `?name=value` there was dropped, `?ssl_verify=full` included, and a
  connection made from such a string ran unverified -- a `tcp::ssl::database` encrypted its link and accepted any
  certificate. Run at v3.3.0 (OpenSSL 4.1.1 and 3.5.10): `connection_options::parse("...[db]?ssl_verify=full")` reads
  `ssl_verify` as `none`, and a `tcp::ssl::database` connected with it to a server whose certificate no trusted CA
  signs came up ready and sent the password a cleartext request asked for. 3.4.0 applies each parameter it knows
  (`channel_binding`, `require_auth`, `ssl_verify`) or refuses the string, naming it. An application of 3.3.0 that
  meant a string to verify the server sets `connection_options::ssl_verify = ssl_verify_mode::full` on the options
  instead (3.3.0 applies the struct's field on a TLS type), and checks every connection string written to verify it.
  3.3.0 also ignored that field on a type that makes no TLS: a `tcp::database` given `ssl_verify = full` on its options
  struct connected in cleartext, unverified, without a word (run at v3.3.0); 3.4.0 refuses it before any link, naming
  the TLS type.

## [3.3.0] - 2026-10-26

### Added

- **Explicit PostgreSQL metrics adapter (Huly QB-154).** Include `<qbm/pgsql/metrics.h>`
  to describe a `stats()` snapshot into `qb::metrics::snapshot`, with caller-owned labels.
  Integer counters remain exact; the last sent query's duration is a seconds gauge.
  No client hook, polling, histogram reconstruction or default instrumentation is added.

- **The connection's side of the reconnect contract (Huly QB-111; `qb/io/reconnect.h`).** A connection reports where
  it stands and why it went down in qb-io's vocabulary, the one qbm-redis uses: `state()` (`idle`, `connecting`,
  `handshaking`, `ready`, `reconnecting`, `down`), `down_reason()` (`user`, `peer`, `protocol`, `retries_exhausted`,
  `handshake_refused`), and three hooks, empty until set and read only on those transitions -- `on_connected()` each
  time the connection becomes ready, `on_disconnected(down_reason)` once for every ready connection lost (the two
  strictly alternate), `on_down(down_reason)` when it reaches `down`. `enable_auto_reconnect(RetryPolicy)` arms a
  reconnection run for a ready connection the server or the network takes away (`disable_auto_reconnect()`,
  `is_reconnecting()`); `connect_with_retry(policy)` makes the policy's attempts up front; `qb::pg::RetryPolicy` is
  `qb::io::reconnect_policy`, the type of `qb::redis::RetryPolicy` and `qb::http::RetryPolicy`. An explicit
  `disconnect()` is terminal whatever the policy, and ends the session. Every connection, the first one included, runs
  the whole handshake before it is ready: authentication and the first ReadyForQuery, then the hook installed with
  `set_handshake(hook)` -- a `task<bool>(qb::pg::handshake_session &)` whose session queues on the link only while
  that handshake runs (a copy kept past it fails with `"handshake over"`), so no other coroutine can slip a query past
  the gate -- then the replay of the listened channels. Work submitted outside `ready` is refused, as before (Huly
  QB-917: `connection is not established`); qbm-redis holds it instead. A refusal -- SQLSTATE class 28 (credentials,
  authorization) or 3D000 (no such database), a server proof that does not verify, a build without OpenSSL asked for
  SCRAM or MD5, or the hook returning `false` -- is terminal (`handshake_refused`, never retried); any other startup
  failure, a link lost during the handshake or a handshake past the attempt's deadline is one more attempt. What was in
  flight when a ready link dropped fails once, with the server's reason or `database disconnected`, and is never
  replayed. `stats()` counts `reconnects` (ready connections reached after a lost one) and `gaps` (gap markers
  emitted), the names qbm-redis uses. Pinned by `integration/connection/reconnect-contract.cpp`.

- **LISTEN survives a reconnection, and the stream says where it has a hole (Huly QB-111).** `listen()`, `unlisten()`
  and `unlisten_all()` maintain the connection's listened set (`listened_channels()`) when the server confirms them;
  every new session replays it at AuthenticationOk, before any other query. A `LISTEN` written as SQL is not tracked
  (the connection says so once, at DEBUG). An explicit `disconnect()` ends the session: the set is forgotten, and a
  later `connect()` is a fresh session -- nothing replayed, no gap. PostgreSQL does not replay the NOTIFYs a session
  missed, so a session that follows an earlier ready one opens a hole, reported when that session is ready -- in
  qbm-redis's order: the hole, then the notifications the session received while it was handshaking (held until
  then), then `on_connected` -- so whoever learns of the hole can resynchronise on the connection at once:
  `notify_co_consumer` places a gap marker in its stream (`notification::kind == notification_kind::gap`,
  `gap.reason == qb::io::gap_reason::reconnect`), `notify_cb_consumer` calls the new `on_gap(qb::io::gap_info)`. A full co-consumer stream is a hole too: the NOTIFYs that do not fit still reach
  `on_notify_dropped` and `stats().notifications_dropped`, and ONE marker (`overflow`, `gap.lost` = the drops,
  coalesced) precedes the next notification the stream takes, or ends what the reader drained. Markers are always on.
  The stream ends only at `down`: `receive()` yields what it holds, then `std::nullopt`. Pinned by the
  `CoConsumer_ARunReplaysTheListenedSetAndMarksTheGap`, `CbConsumer_OnGapComesBeforeTheNextNotify`,
  `CoConsumer_ANotifyDuringTheHookIsHeldBehindTheMarker`, `CbConsumer_ADisconnectFromOnGapStopsTheRelease`,
  `CoConsumer_TheStreamEndsOnlyAtDown`, `CoConsumer_AnOverflowIsOneCoalescedGapMarker`,
  `AnExplicitDisconnectEndsTheListeningSession` and `ARawListenIsNotReplayed` cases of
  `integration/notify/listen-notify.cpp`. ABI: `qb::pg::notification` grows by `kind` and `gap` and `qb::pg::stats` by
  two counters (additive member growth in qbm types, allowed under the 3.3.0 ABI reading and pinned by a
  `static_assert` against a mirror layout) -- consumers recompile with the train.

- **A server error keeps every field the server sent, and notices reach a handler (Huly QB-108).** The client
  decoded all the ErrorResponse fields and kept four (message, severity, SQLSTATE, detail): `constraint_name` -- the
  field a handler of 23505 wants -- `table_name`, `schema_name`, `column_name`, `data_type_name`, `hint`, `position`,
  `internal_query`, `internal_position`, `where`, `file_name`, `line` and `routine` were dropped, and `V`, the
  non-localized severity, was not even decoded. They now live in one public `qb::pg::server_error_fields`, shared by the
  error's copies (`db_error::server_fields()`, null for an error the client raised) and read through `std::string_view`
  accessors (`db_error::constraint_name()`, ...), empty when absent. `database::on_notice(fn)` receives every
  NoticeResponse with the same fields (`qb::pg::notice`); without a handler a notice is logged at INFO, as before; an
  exception escaping the handler is contained. The decoder's `qb::pg::detail::notice_message` now derives from the
  public struct, so one definition of the fields remains. ABI: `db_error` -- and so every `Reply<T>`, which embeds one
  -- grows by one `std::shared_ptr` (16 bytes on a 64-bit target, allocated only for a server error, pinned by a
  `static_assert`); additive member growth in a qbm class, allowed under the 3.3.0 ABI reading -- consumers recompile
  with the train.

- **`database::stats()` and `database::on_query_complete()` (Huly QB-115).** `stats()` returns a `qb::pg::stats`
  snapshot by value: monotonic `std::uint64_t` counts since construction — `queries`, `errors`, `bytes_sent`,
  `bytes_received` (PostgreSQL protocol bytes, the handshake included, TLS framing excluded), `notifications_received`,
  `notifications_dropped` (what a `notify_co_consumer`'s bounded channel refused), `prepared_hits`, `prepared_misses`,
  `prepared_evicted` — and `last_query_duration`. `on_query_complete(fn)` calls `fn` once per completed query with a
  `qb::pg::query_info` (`kind` — `qb::pg::query_kind` — `name`, `sql`, `duration`, `ok`, `error`), on the connection's
  thread, before the query's own callback or awaiter; an exception escaping it is contained and logged. A query is one
  round trip of the serial queue; one that failed before it was sent (refused locally, drained by a disconnect) is
  counted and reported with a zero duration. Without a hook a completion pays one predictable branch; the duration
  costs one clock read per query on a busy connection (the ReadyForQuery instant ends one query and stamps the next).
  New header `qbm/pgsql/stats.h`. ABI: `Database` gains the counters, the hook and the clock state (additive member
  growth in a qbm class, allowed under the 3.3.0 ABI reading); the internal `ISqlQuery` gains the pure virtual
  `describe()`, and `Transaction::fail_all_pending` an optional `drained_query_observer *` — consumers recompile with
  the train.

- **The prepared-statement cache has a public bound, and counts its hits and misses (Huly QB-207).**
  `db.prepared_cache_capacity(n)` sets the LRU's bound (100 by default; `0` restores it) and
  `db.prepared_cache_capacity()` reads it. `PreparedStorage::hits()` / `misses()` count the named executions found
  in the cache / refused because the name was not cached, beside `evicted_count()`; the inline `query(sql, args...)`
  path's unnamed statement is not counted. ABI: `PreparedStorage` gains three members (the queue of owed Closes and
  the two counters) — additive member growth in a qbm class, allowed under the 3.3.0 ABI reading; consumers
  recompile with the train.

- **UUID, timestamptz, NUMERIC, JSON and JSONB arrays have typed result codecs (Huly QB-206).**
  Read one-dimensional arrays as `std::vector<T>` or `std::vector<std::optional<T>>` for NULL elements.
  Prepared queries request binary for all five array OIDs; simple-query text arrays decode too.
  Timestamp and JSON/JSONB array text quotes and escapes each element, preserving JSON `null`
  separately from SQL NULL. The existing binary parameter path and seven earlier element types
  keep their contracts; multi-dimensional arrays remain unsupported. `results::json()` exports
  these binary arrays as text with NULL elements and lower bounds preserved. JSON/JSONB elements
  retain their wire text, including long decimals, without converting through a JSON DOM.

- **A coroutine parked on PostgreSQL says so in qb's `CoroutineScheduler::dump()` (Huly QB-71).** `pg_awaiter` (every
  `pg_reply_awaiter<T>`: a query, an execute, a prepare, a transaction step) and `connect_awaiter` begin their
  `await_suspend` with `qb::io::async::track_suspension(h, ...)`: with suspension tracking on, the dump shows the
  coroutine waiting on `"pgsql"` or `"pgsql connect"`, for how long. An awaiter without the call would leave the
  coroutine with the record of its previous wait, ageing. Off -- the default -- the call is one predictable branch.
  Pinned by `TheDumpSaysACoroutineWaitsOnAConnectThenAQuery` in `tests/integration/api/coro-api.cpp`; qb's
  `scripts/check-awaiter-tracking.py`, run over this module from the superproject, refuses an awaiter without it.

### Changed

- **Qualified timestamp converters share an inline binary decoder.** Direct
  `const`/reference-qualified `TypeConverter` instantiations and the existing out-of-line
  `qb::wall_time` specialization use the same template implementation. Qualified calls
  can inline it without paying an additional call to the canonical specialization.
  Raw and legacy-prefixed representations, negative fractional timestamps and
  malformed-buffer diagnostics are unchanged.

- **Behaviour change -- `connect()` resolves, and `is_connected()` is true, only once the handshake ran (Huly
  QB-111).** The connected flag used to be set at AuthenticationOk, before the first ReadyForQuery, and
  `is_connected()` was the io base's flag -- true on a database that had never connected. `connect()` and
  `connect_with_retry()` now resolve when the handshake succeeded -- authentication, the first ReadyForQuery, the hook
  installed with `set_handshake()` and the LISTEN replay -- (`true`) or the attempt failed, was refused or superseded
  (`false`); a connect while a connection, a handshake or a run is in progress resolves `false` at once, and one on a
  ready connection `true` at once. `is_connected()` is `state() == ready`. A server that refuses the session after
  AuthenticationOk -- 3D000, the database does not exist -- now fails the connect: it used to resolve it.
  `connect(dsn)` and `connect(connection_options)` change the stored options only while the connection is idle or
  down, so a live connection, and the run that may recover it, keep theirs. `prepare_reconnect()` does nothing while a
  connection, a handshake or a run owns the link: it used to close the live socket under the connection.

- **Behaviour change -- a `notify_co_consumer`'s stream ends only at `down`, and it carries gap markers (Huly
  QB-111).** A lost link used to close `receive()`'s channel; with a reconnection run armed it now stays open across
  the loss, and the new session's notifications follow a gap marker, queued when it is ready. Without a run, or after `disconnect()`, the loss is
  terminal and the stream ends as before. A reader distinguishes a marker by `notification::kind` -- a loop that only
  reads `channel` and `payload` sees an element with both empty where the stream has a hole.

- **Source change -- `notify_cb_consumer` is a callback-only consumer (Huly QB-1092).** It was an alias of
  `notify_co_consumer`: every NOTIFY went to `on_notify` AND into `receive()`'s bounded queue (8192 by default), which
  a callback-only program never reads -- the queue kept up to 8192 payloads alive, then every later NOTIFY was counted
  in `stats().notifications_dropped` and logged as dropped although the callback had handled it. It is now its own
  class: `on_notify` only, nothing queued, nothing dropped; an exception escaping the callback is contained (a
  non-`std` one too). A program that called `receive()`, `on_notify_dropped()` or `notify_channel_capacity()` on a
  `notify_cb_consumer` uses `notify_co_consumer`, which is unchanged. Pinned by `CbConsumer_RetainsNothingAndDropsNothing`
  (8192 + 8 notifications, all delivered, none dropped) and `CbConsumer_OnNotifyCallbackThrows_StillDelivers`.

- **NUMERIC, timestamp and array rendering retain their contracts (Huly QB-206).**
  NUMERIC formats its limbs with integer conversion instead of `printf`, transfers decoded text into its owning
  carrier, and renders that carrier directly inside arrays. UTC timestamp text uses the existing qb calendar
  and a stack buffer for years 1970–9999; other years keep the previous formatter. JSON/JSONB array projection
  borrows element text only while rendering.
  The final result owns its text; public types, scale, special values, NULLs and wire-format selection are unchanged.
  Completed JSON row objects move into the output array instead of copying their keys and strings.
  Repeated exports preserve the source result and each returned projection remains independently owned.

- **`results::json()` writes a binary array's literal in place (Huly QB-1087).** QB-206 asks for `uuid[]`,
  `timestamptz[]`, `numeric[]`, `json[]` and `jsonb[]` results in binary, so the export re-renders the
  literal the text format would have carried. It decoded the array into a vector of typed values, built a string
  per UUID, timestamp and NUMERIC element (two for a NUMERIC with a fraction), grew the literal from an
  eight-bytes-per-element guess, escaped quoted text with a call per escaped byte, and copied the whole
  literal again behind its `[lower:upper]=` bounds. It now validates the framing once, writes the bounds first
  and appends every element into one string reserved from the wire size: UUID and timestamp text through
  `append_text`, NUMERIC limbs decoded straight into the output (`append_pg_numeric_text`, which
  `decode_pg_numeric` and `from_binary` share), quoted text escaped without a branch per byte. callgrind, g++-14
  Release, one 32-element array with 16 NULLs (`BM_JsonExportExtendedArray`), instructions per export:
  uuid 10692 -> 5715, timestamptz 18935 -> 10217, numeric 35492 -> 12685, json 20899 -> 12874, jsonb
  21028 -> 12938, int4 7634 -> 5416, text 9042 -> 5535; on json, the branch simulator's mispredictions fall from
  173 to 26.
  Every spelling is unchanged, pinned by a test that also passes on the previous renderer, and NUMERIC by a
  differential test against the string-building decoder over 20 000 random headers. `render_pg_array_text`
  writes its elements through the same appenders. A malformed array that is wrong in two places may report the
  framing fault before the element fault; both throw.

- **`encode_pg_numeric` writes its limbs in place (Huly QB-1088).** Encoding a NUMERIC parameter built the
  integer and fraction digits in strings, padded each into a new one by concatenation, collected the limbs in
  a `std::vector<int>` and grew the output with an insert per 16-bit word. type_converter.cpp exhausts g++'s
  `inline-unit-growth` budget, so whether those string helpers were inlined into the function depended on the
  rest of the TU: under `-march=native`, the benchmarks preset's, train 3's rewrite of the TU left two
  `std::string` move constructors out of line (1641 -> 1411 instructions, +28 instructions per call), while
  the portable `-march=x86-64` build was unaffected. The encoder now reads each limb straight from the digits
  into one output buffer, the only allocation: 858 instructions whose only calls are the buffer's, and per
  `BM_EncodeWideNumeric` call (callgrind, g++-14) 3892 -> 696 instructions with `-march=native` and
  3927 -> 698 with `-march=x86-64`. Its bytes and rejections are those of the string-building encoder, held
  by a differential test over 20000 random decimal texts and the edge cases.

- **Typed JSONB decoding combines precision validation and DOM construction where supported (Huly QB-945).**
  Audited nlohmann versions and configurations reuse its DOM builder and numeric formatter.
  Other configurations keep the checked public parser and its position metadata.
  Value/error contracts, public API and carrier layout remain unchanged. A later rejected
  number can follow allocation of a DOM prefix, which is destroyed during unwinding.

- **A multi-statement simple query whose statements return rows of different shapes now fails instead of
  mixing them (Huly QB-122).** `execute("SELECT …; SELECT …", …)` collected every statement's rows into ONE
  result under the LAST RowDescription, undocumented: the earlier statement's rows were then decoded against
  the later statement's columns -- a `field_type_mismatch` or an `out_of_range` at best, a wrong value in
  silence at worst. Statements of the same shape (column count, types, formats) still merge into one result
  as before; a different shape arriving after rows were collected fails the query with a `client_error`, once
  the server has finished with it, so the connection stays usable -- exactly the queries that returned wrong
  data. An earlier statement that returned no rows is superseded, as before. Documented in
  `readme/results.md` and the llm gotchas.

### Fixed

- **CancelRequest test observation ordering (Huly QB-113).** Read the fake backend's
  startup-complete flag after joining its thread. Receiving the startup messages
  does not order the server's later flag publication; the early assertion could
  fail despite a successful cancellation. Runtime behavior is unchanged.

- **Inline the shared timestamp decode into the canonical entry on GCC and Clang.**
  `TypeConverter<qb::wall_time>::from_binary` uses `[[gnu::flatten]]` on these compilers; MSVC keeps its existing
  definition. The shared `wall_time_from_binary` validation, eight-byte and prefixed inputs, negative epochs and
  cv/ref forms are unchanged. Earlier macOS timings are not measurements of this composed source.

- **Primitive-reader test comments name the current branches (Huly QB-1102).** Correct the
  binary auto-detection reference and replace retired module/SQLSTATE/boolean-reader coordinates
  with their actual symbols. No decoder, query path or test assertion changes.

- **`connect(dsn, raw_io)` runs the handshake on the transport it is given (Huly QB-1096).** The overload was
  documented as adopting an already-connected transport, but it stored the transport and then dialled `dsn` itself:
  the transport was never used (and stayed open in the client until the next connect). It now adopts it for the FIRST
  connection of the lifecycle -- the whole handshake (authentication, the hook, the LISTEN replay) runs on it -- while
  `dsn` still names the session and the address a reconnection run or a later `connect()` dials. On
  `tcp::ssl::database` the caller must already have run the PostgreSQL TLS negotiation on it (the SSLRequest, the
  server's `'S'`, the TLS handshake). A transport that is not open fails the attempt (`down`, `down_reason::peer`);
  on a busy or ready connection the call resolves `false` and closes the moved-in transport unused, since the
  connection already has its link. Pinned daemon-free by `system/connection/adopted-transport.cpp`: adoption, a
  reconnection dialling the DSN, a closed transport, a ready client, and a TLS-negotiated transport on a secure
  database.

- **A bare reconnect starts with an empty prepared-statement cache (Huly QB-1095).** Prepared statements belong to
  the backend session, but only `prepare_reconnect()` cleared the cache: `connect()` after `disconnect()` -- a
  supported path -- kept it, so an `execute(name)` of a statement the old backend held passed the client's check (a
  cache hit), was sent, and failed on the server with 26000 (`invalid_sql_statement_name`) instead of being refused
  client-side. Every connect path now resets the per-backend state where it installs the new transport: the statement
  cache (and the protocol `Close` messages still owed to it), the ParameterStatus cache and the transaction status.
  Pinned by `ABareReconnectStartsWithAnEmptyStatementCache`.

- **A prepared statement the cache evicts is closed on the server (Huly QB-207).** The LRU's eviction was local
  bookkeeping only: the backend kept every statement the connection ever prepared — 101 after 101 prepares into the
  default 100-slot cache, without bound on a long-lived session — and preparing an evicted name again, the recovery the
  client's "not registered" error asks for, failed on the server with 42P05 (`prepared statement "…" already
  exists`). A Parse now makes room before it is written and sends `Close('S', name)` for the statement it pushes out
  ahead of itself in the same message (no round trip is added; the existing CloseComplete handler absorbs the reply).
  Every other eviction — a shrink of the bound — queues its Closes for the next Parse or Bind. The unnamed statement is
  never closed. Pinned by `LruEvictionClosesTheEvictedStatementOnTheServer` and
  `PreparedCacheCapacityBoundsTheServerSideStatements` against a live server (`pg_prepared_statements`) and
  `EvictingParseCarriesTheCloseInItsOwnMessage` on the wire bytes.
- **Shrinking the prepared-statement cache keeps exactly the new bound (Huly QB-207).** `PreparedStorage::set_max_size`
  applied the pre-insertion rule (make room for one more) and left a shrunk cache one entry below the capacity it had
  just been given. Pinned by `SetMaxSizeShrinksToTheNewBoundExactly`.
- **`Database::disconnect()` ends the server backend (with qb's Huly QB-1060).** qb-io's standalone
  `dispose()` left the socket untouched, so the backend lived until the `Database` was destroyed. With
  qb's fix the sending side is shut down at teardown, the server reads EOF and the backend leaves
  `pg_stat_activity`; the descriptor is released at destruction or the next `connect()`. Pinned by
  `ConnectionLifecycle.DisconnectEndsTheServerBackend`.
- **A row difference holds any two row ordinals (Huly QB-986).** `resultset::difference_type` -- and with it
  `row::difference_type`, the type of `row_a - row_b` -- was a 32-bit `integer` while its own row iterator already
  measured distances in `std::ptrdiff_t`. Row ordinals are 32-bit unsigned, so past `INT32_MAX` they converted to
  negative values and the subtraction overflowed. The container's `difference_type` is now the iterator's
  `std::ptrdiff_t`, which a `static_assert` requires to be wider than an ordinal; widening is source compatible, and
  the iterators, whose `advance()` already took `std::ptrdiff_t`, are unchanged.
- **The PostgreSQL guides use the binary NUMERIC marker and document installed package consumption (Huly QB-689, QB-694).**
  The prepared-statement recipe binds `qb::pg::detail::numeric` for OID 1700 and decodes the result with the matching
  converter; a plain decimal string is not binary NUMERIC. The integration page covers source and installed CMake
  targets, including the dependency on an installed qb package.
- **System and integration test fixtures keep workers and coroutine state alive on fatal exits (Huly QB-406, QB-412).**
  CancelRequest workers join before listener state dies; the resilience fixture destroys
  suspended frames before releasing the database and its result flags.
- **The connect timeout suite distinguishes a real handshake deadline from native errors (Huly QB-439).**
  A silent loopback backend accepts StartupMessage and stays open until the configured timer
  ends the attempt. Bad TLS material now targets a local listener that detects fallback TCP.
- **API documentation checks reject comment-only names and invalid later citations (Huly QB-561, QB-562).**
  The shipped guard indexes C++ code without comments or literals and examines every
  citation on a line before accepting it.
- **Scheduled tests and documentation checks select their intended inputs (Huly QB-558–560, QB-621).**
  Nightly uses paired `develop` branches, doc-lint triggers on checker and workflow edits,
  the pull request template points to the public superbuild recipe, and clang-tidy includes
  module headers.
- **NOTIFY rejects payloads at the server's byte boundary (Huly QB-996).** Both callback
  and coroutine forms accept 7,999 bytes and reject 8,000 bytes or more locally, before
  queuing SQL. The local `client_error` retains its existing code `"00000"`; the connection
  remains usable and no notification is published for the rejected payload.
- **Async cancellation waits for the socket direction TLS needs (Huly QB-1001).** A native
  TLS write that needs peer input now waits for readability alone instead of repeatedly
  waking on a writable socket. Plain writes wait for writability; custom secure transports
  without native TLS state keep the combined read/write fallback.
- **Present optional field reads check SQL NULL once (Huly QB-646).** Scalar and optional
  reads share the format- and OID-aware conversion after the public NULL decision.
  Empty text stays present; SQL NULL, nested optionals and typed errors keep their contract.

- **Concurrent unverified TLS connects emit one warning without a data race (Huly QB-628).**
  The warning flag is shared by each TLS client specialization and can be reached from different
  actor cores; its one-time decision is now atomic. Verified TLS and plain connections do not
  enter the warning branch, and query execution pays no extra cost.
- **`notify()` preserves payload text with either PostgreSQL string setting (Huly QB-630).**
  Both callback and coroutine forms now use a dollar-quoted literal whose first closing match
  follows the entire payload, including when its suffix overlaps the closing tag. This leaves
  backslashes, apostrophes, and multibyte characters such as SJIS `表` untouched by SQL escaping,
  while preserving the callback's single simple-query command.
  Channel identifiers remain quoted; empty payloads still omit the payload clause.
- **Copies of `PreparedStorage` own their LRU index (Huly QB-649).** A copied cache previously
  kept list iterators from the source. Copy construction rebuilds the index, and copy assignment
  leaves the destination intact if building the replacement fails. The database still owns a
  single cache per connection; this corrects direct use of the storage value type. Move assignment
  also guards self-move, which otherwise left a populated map with an emptied LRU list.
- **A const prepared-storage lookup updates recency without casting away const (Huly QB-993).**
  The LRU list is mutable cache bookkeeping, so `get()` can promote an entry on a genuinely
  const storage object without modifying a const subobject through `const_cast`.
- **Prepared-storage hits preserve their LRU nodes (Huly QB-994).** `get()` and an existing-name
  `push()` now relink the node in place. Promotion no longer allocates a replacement node or
  leaves a dangling map iterator if an allocation fails.
- **Named row extraction rejects too few column names before touching outputs (Huly QB-647).**
  Variadic `row.to({names...}, targets...)` now throws the same `db_error` as the tuple overload
  when names run out, instead of reading beyond the initializer list. Zero or one name for
  two targets leaves both targets unchanged.
- **Row ordinals remain correct past 32767 rows (Huly QB-648).** `row.row_index()` now returns
  the result-set row size type rather than the 16-bit column count type; row differences across
  that boundary no longer wrap.
- **Input field-buffer seeks from end use the position after the last byte (Huly QB-662).**
  `seekoff(0, end)` now reaches EOF, `seekoff(-1, end)` reaches the last byte, and out-of-range
  seeks fail before pointer arithmetic, including on an empty range.
- **Callback savepoint failures stay within their savepoint (Huly QB-625).** Once `SAVEPOINT` succeeds,
  a failed child rolls back to it and releases it before the outer callback block continues. The
  savepoint error callback runs once after cleanup, including when the body callback throws;
  a failed create or cleanup still aborts the outer block. A failure already recorded earlier
  in the same fluent chain keeps its original error after a later savepoint recovers.
- **A root `then` callback exception is visible (Huly QB-661).** It becomes a client error for
  the following `error` callback and `await()` status; already completed SQL is not undone.
- **Invalid `execute` success callbacks fail compilation (Huly QB-624).** Simple and prepared
  callback calls accept `(Transaction&)` or `(Transaction&, resultset)`; an incompatible
  signature can no longer compile while silently omitting its query.
- **Reconnect guidance matches the supported client path (Huly QB-202).** Calling
  ordinary `connect()` after `disconnect()` on the same object performs a fresh handshake;
  `prepare_reconnect()` is an optional explicit fd and per-backend state reset.
  The README, connection guide, public reference, and header now describe that contract.
- **Typed JSONB reads reject decimal value changes (Huly QB-945).**
  `field.as<qb::jsonb>()` now throws `client_error` if nlohmann would round a
  PostgreSQL JSONB number, including nested decimals and integers outside its
  integer ranges and `1e400` beyond the DOM floating range. Malformed JSON
  keeps its separate parse error; equal decimal values with different spellings remain valid.
  `field.jsonb_text()` exposes the server's canonical text without parsing or
  copying, with OID/format/version checks and backing-row lifetime;
  `jsonb_text_copy()` keeps an owning copy. The `qb::jsonb` layout is unchanged.
- **Overlapping inline parameterized queries keep their own SQL (Huly QB-106).**
  `query(sql, args...)` now keeps Parse/Describe and Bind/Execute in one queued command.
  Two coroutines on one connection can no longer replace the unnamed statement between
  those phases and return another query's plausible result. The two server round-trips
  and per-column result formats remain as before.
- **Overlapping COPY calls keep their data with the admitted command (Huly QB-629).** A second
  `copy_out` or `copy_in` on one connection now fails explicitly before sending SQL or invoking
  its sink/source. Previously it replaced the first command's callback: the first COPY OUT
  delivered its rows to the second sink, while the first COPY IN read the second source and
  loaded the wrong table. A plain COPY query queued ahead cannot borrow a later `copy_in`
  source. Destroying an awaiting coroutine detaches its callback immediately while its
  command keeps the COPY reservation until completion; sequential COPY and connection
  reuse still work. COPY OUT keeps its active sink and owned captures alive through each
  invocation, including when that sink destroys its own waiter or disconnects the connection;
  later chunks cannot invoke the detached sink. Ordinary chunk delivery borrows the operation
  and sink without copying either shared owner; cancellation or completion during the call
  retains the needed ownership in the outermost invocation until it returns, including nested calls.
  If a source destroys its own awaiting coroutine inside a callback,
  the returned chunk is discarded and the command sends one `CopyFail` before any
  further source call.
- **Present empty text and binary numeric values stay correct through `field::as<std::optional<T>>()` (Huly QB-646).**
  SQL NULL metadata now decides whether the optional is empty; a present value is decoded through `T` with
  its column format and OID. `results::json()` keeps an empty string as `""` rather than JSON null, and
  binary `int8` read as `optional<double>` converts numerically instead of reinterpreting its bytes.
- **Binary JSON and JSONB decoding keeps arrays of pairs as arrays (Huly QB-944).**
  `field.as<qb::jsonb>()` and the direct JSON binary decoder used to reinterpret
  `[[1,2]]` as an object despite PostgreSQL sending ordinary JSON text with no
  object marker. Both now parse that text without changing its structure; binary
  version checks and parse errors still fail loudly.
- **`results::json()` decodes binary result columns before stringifying them (Huly QB-943).**
  Prepared `int8`, `float8` and other binary columns used to become JSON strings containing
  PostgreSQL wire bytes. The export keeps its existing string-valued contract: scalar
  values use the column OID's text formatter, JSONB keeps PostgreSQL's canonical text
  exactly (including pair arrays and arbitrary-precision decimals), SQL NULL is JSON
  null, and empty TEXT is `""`. BYTEA is `\x` hex; one-dimensional arrays preserve
  NULL elements and non-1 lower bounds as `[lower:upper]=...`. Unsupported binary OIDs,
  JSONB versions and overflowing array bounds fail loudly instead of exporting bytes
  or a changed value.
- **Fragmented `ReadyForQuery` completes as soon as its final byte arrives (Huly QB-626).** The
  framer no longer asks for another five bytes after it has already consumed the header; a
  six-byte response split 5+1 or 1+4+1 no longer leaves the next query waiting.
- **A local prepared-statement error leaves the connection ready (Huly QB-659).** A fluent
  `.error(...)` branch with no query no longer clears readiness permanently; a following
  valid query is sent without waiting for a server response that cannot arrive.
- **`disconnect()` from a query callback no longer re-enters a completed query (Huly QB-627).**
  The active query is removed before its callback, and queued failures wait until that callback
  returns so its transaction owner stays alive. The same lifetime guard covers fluent
  `.then(...)` / `.error(...)` callbacks invoked while a transaction command is popped;
  disconnect there cannot destroy the parent before the traversal finishes. Success and
  error callbacks complete once; queued work fails once.
- **Callback commands on a disconnected database fail immediately (Huly QB-917).** The
  common command queue rejects callback `execute`, prepared `execute` and `prepare` before
  serialization, delivers their error callback once, and records a failed status for
  `await()`, matching the coroutine overloads' closed-handle behavior.
- **`notify_co_consumer::receive()` serves the next connection (Huly QB-252).** A disconnect closes the consumer's
  queue, and a channel closes for good: after a reconnect every NOTIFY was dropped -- and logged as "buffer full" --
  and `receive()` yielded `std::nullopt` for ever, so the documented advice was to build a new consumer. The queue
  is now replaced on the first `receive()` or NOTIFY of the next connection, carrying over in order what was
  received and not yet read. LISTEN still has to be re-issued: the subscription belongs to the session.
- **`disconnect()` is safe from a coroutine (Huly QB-253).** It closed the socket and then ran one `EVRUN_NOWAIT`
  loop pass to observe the close, and from a coroutine body that pass re-entered the coroutine scheduler: an abort in
  a debug build, which the documentation answered with "call it from a callback or `main()`" and the
  `07-listen-notify` example by not calling it. It now completes the teardown in the call through qb-io's
  `disconnect_now()`, as qbm-redis's `disconnect()` does -- no loop pass, so no other watcher, deferred callback or
  coroutine runs under the caller -- and still fails every in-flight and queued query first.
- **A reconnection without `prepare_reconnect()` no longer sends the previous connection's queries first (Huly
  QB-202).** `disconnect()` fails the queued queries, but their bytes stayed in the client's output buffer, and the
  bare reconnect path -- `connect()` after `disconnect()`, supported and tested -- sent them ahead of the
  StartupMessage: the server refused the connection. Every connect path now clears both buffers, with the protocols,
  where it installs the new transport (qb-io's `reset_for_reconnect()`).

### Documentation

- **Connection and quickstart guidance now follows the public API and coroutine lifetime rules (Huly QB-690, QB-691, QB-693, QB-695, QB-622).** The connect reference names `AuthenticationOk` as the success transition, removes an undeclared `qb::pg::init`, gives the cancel watchdog a named coroutine frame, points `main.cpp` at the complete standalone program, and keeps the support policy version-independent.

- **The stale `@todo COPY` comment in `pgsql.h` is gone (Huly QB-120)** -- it said COPY was "not a product
  feature yet" while `copy_in` / `copy_out` ship and are tested; the comment now says what is supported and
  that CopyBoth is not.
- **`readme/types.md` no longer says vectors of other element types fail to bind** -- binding works for any
  element type with a PostgreSQL array companion (`uuid`, `numeric`, `json` / `jsonb`, the date and time types);
  decoding them back is what is still limited to the seven listed.
- **Two `readme/transaction.md` citations re-derived (Huly QB-254).** The `begin` and `savepoint` ranges of
  `commands.h` started one line early, on the blank line above each; found by the strengthened
  `scripts/cite-check.py`.

## [3.2.1] - 2026-09-24

Lockstep release with the qb 3.2.1 train; no change in this repository (the version says compatible, this section says unchanged).

## [3.2.0] - 2026-09-21

### Added

- **`cancel_async()` -- the out-of-band CancelRequest without blocking the event loop, TLS
  included (Huly QB-113).** `cancel()` opens its second socket with a BLOCKING connect + send,
  capped at `min(connect_timeout, 2 s)`; fired from a timer on the core's loop -- the natural place
  -- it parked every actor of that core for the duration, and it sent the request in plaintext even
  on a secure database, which a `hostssl`-only server rejects. It was the one blocking call in the
  client, listed as such in both llm docs and three readme pages. `cancel_async()` (`task<bool>`)
  is the same request driven by the async connector the session itself connects through:
  `qb::io::async::tcp::connect` for a plain database, the STARTTLS connector with
  `postgres_ssl_negotiator` -- SSLRequest, the server's `'S'`, the TLS handshake -- for a secure
  one, the coroutine suspended meanwhile; then the 16 bytes written non-blocking (a would-block
  parks the coroutine on the socket's readiness). A secure database never falls back to
  plaintext: a server that declines SSL on the cancel connection fails the cancel, the rule the
  session's connect applies. Same connect budget as `cancel()`, same verdict (57014 on the
  awaiting caller, the connection survives). `cancel()` stays, unchanged on the wire: the two share
  `cancel_request_packet()`, and the TLS context builder is shared with the session's connect
  (`make_client_tls_context()`). Tests: a fake backend that hands out the BackendKeyData and reads
  the second connection (`system/connection/cancel-request-wire.cpp`: the exact 16 bytes, the
  loop's next turn running BEFORE the cancel completes, `cancel()` sending the same bytes, both
  false on a never-connected database), the coroutine twin of `CancelInFlightQuery` and a TLS twin
  in `connection-ssl` whose session is asserted TLS through `pg_stat_ssl`.

### Fixed

- **Array serde is fail-loud (Huly QB-109).** A NULL element decoded to a default-constructed
  element (`{1,NULL,3}` read as `{1,0,3}`, `{'a',NULL,'c'}` as `{"a","","c"}`); it throws
  `value_is_null` now, naming the way out, unless the column is read as
  `std::vector<std::optional<T>>` -- supported for every array type on both the result and the
  parameter side, where a `nullopt` element binds as the -1 length with the has-null flag raised.
  A multi-dimensional array was flattened row-major; it throws `field_type_mismatch` (unnest it
  in SQL, or read the column as text). A malformed value decoded to an empty or PARTIAL vector; it
  throws `client_error`. And the TEXT format (the simple query protocol) is parsed and rendered --
  `from_text` returned `{}` and `to_text` `""` for every array -- with quoting and escapes, the
  bare `NULL`, `{}`, the `[lo:hi]=` decoration and whitespace-inside-a-bare-element refused as
  `array_in` refuses it; the multi-dimensional literal is refused like its binary twin.
  `decode_pg_array` / `encode_pg_array` / `parse_pg_array_text` / `render_pg_array_text` are the
  four functions, `TypeConverter<std::vector<std::optional<T>>>` the new specialisations.

## [3.1.0] - 2026-08-30

Lockstep release with the qb 3.1.0 train. In this repository only two `qbFunctions.cmake`
citations re-keyed (a comment grew upstream).

## [3.0.1] - 2026-08-29

Lockstep patch with the qb 3.0.1 train (cut for qb-examples, Huly QB-4). In this repository only
tooling: a nightly CI run against qb's `develop` of the day, and `scripts/gen-llms-txt.py` strips
HTML comments by scanning rather than by regex.

## [3.0.0] - 2026-08-20

Tracks changes not yet part of a tagged release. Since 2026-08-11 that is **both** branches:
`main` was fast-forwarded to `develop` for the release, so the module version is **3.0.0** on either,
in lockstep with the qb framework; see the qb CHANGELOG for what makes that release major.

### Removed

- **BREAKING — `resultset.inl`, `transaction.inl` and `transaction_coro.inl` no longer exist.**
  Every definition moved verbatim into the header that already included it, at exactly the position
  the `#include` occupied, so none changed and none was dropped. The counts are identical on both
  axes before and after — 43 `template<…>` headers and 22 `inline` definitions in total:

  | was | now | `template<` | `inline` |
  |---|---|---|---|
  | `resultset.inl` (204 L) | tail of `resultset.h` (was included from [`resultset.h` L839](https://github.com/isndev/qbm-pgsql/blob/0b4b9ee3516a08c0b456ab5ca2551bb7e3a61e45/src/resultset.h#L839)) | 18 → 18 | 5 → 5 |
  | `transaction.inl` (528 L) | tail of `commands.h` (was included from [`commands.h` L703](https://github.com/isndev/qbm-pgsql/blob/0b4b9ee3516a08c0b456ab5ca2551bb7e3a61e45/src/commands.h#L703)) | 25 → 25 | 17 → 17 |
  | `transaction_coro.inl` (262 L) | tail of `commands.h`, inside `namespace qb::pg::detail` (was included from [`transaction.inl` L526](https://github.com/isndev/qbm-pgsql/blob/0b4b9ee3516a08c0b456ab5ca2551bb7e3a61e45/src/transaction.inl#L526)) | *(counted with `commands.h` above)* | |

  (`transaction.inl` is 528 lines, not the 527 `wc -l` reports — it ships without a trailing
  newline.)

  The bodies land in `commands.h`, **not** `transaction.h`, because `commands.h` is the header that
  closes the declaration cycle: `transaction.h` only declares `Transaction`, while the bodies need
  the complete command types that `commands.h` defines (and `commands.h` includes `transaction.h`
  at `:26`). This is the same structural constraint that put `qb::Actor`'s bodies at the tail of
  `VirtualCore.h`. `transaction.cpp`, which used to include `transaction.inl` directly, now reaches
  them through `commands.h`.

  Verified by comparing the preprocessed token stream of `commands.h` and `resultset.h` before and
  after: both are identical (`commands.h` differs by exactly one blank line and zero tokens). A
  control confirmed the comparison can fail. [`resultset.h` L1-L838](https://github.com/isndev/qbm-pgsql/blob/8abbbd2964f393de77011d9e0416ea3a2a962284/src/qbm/pgsql/resultset.h#L1-L838) and [`commands.h` L1-L702](https://github.com/isndev/qbm-pgsql/blob/8abbbd2964f393de77011d9e0416ea3a2a962284/src/qbm/pgsql/commands.h#L1-L702) are
  unchanged, so existing citations into either class still land.

  This only breaks a consumer who included a fragment **directly** — `#include
  <qbm/pgsql/resultset.inl>` and friends. None was a supported spelling: two of the three could not
  compile alone and qb's installed-header gate carried them as named "by-design fragment"
  exclusions. Use `<qbm/pgsql/resultset.h>`, `<qbm/pgsql/commands.h>`, or the `<qbm/pgsql/pgsql.h>`
  umbrella.

### Fixed

- **`CMakeLists.txt` had no `cmake_minimum_required()`, and a standalone configure died on an
  unhelpful error.** CMake reported `No cmake_minimum_required command is present` alongside
  `Unknown CMake command "qb_status_message"` — which reads like a missing include rather than
  "wrong entry point". This module is built from the qb-dev superproject, which loads qb's CMake
  helpers first; an *installed* qb ships none of them (`lib/cmake/qb/` carries only `qbConfig`,
  `qbConfigVersion`, `qbTargets` and the `Find` modules), so pointing `CMAKE_PREFIX_PATH` at one
  does not help — the exact mistake the old error invited. There is now a
  `cmake_minimum_required(VERSION 3.24)` and a guard that names the constraint and points at the
  superproject root and the `package` preset.

- **`transaction_coro.inl` ran seven `#include` directives inside `namespace qb::pg::detail`.**
  It was spliced into [`transaction.inl` L526](https://github.com/isndev/qbm-pgsql/blob/0b4b9ee3516a08c0b456ab5ca2551bb7e3a61e45/src/transaction.inl#L526), which is *between* that namespace's braces, so its own
  `#include <cctype> <filesystem> <fstream> <sstream> <string>` and two local includes were
  processed in there. They were harmless only because `transaction.inl`'s block, at namespace scope,
  had already pulled the same headers in first — the fragment silently depended on its includer to
  neutralise its own includes. Deleting `<fstream>` from that block was measured to reparse
  `<fstream>` inside the namespace, declaring `qb::pg::detail::std` and producing 20 errors led by
  `no template named 'basic_streambuf'; did you mean '::std::basic_streambuf'?`.

  The merge hoists all seven to namespace scope, which makes that unreachable. Confirmed free: the
  preprocessed token stream is unchanged, because the includes were no-ops at both positions.

### Changed

- **Logging call sites use qb's prefixed `QB_LOG_*` macros** (65 sites). qb 3.0.0 renamed
  `LOG_DEBUG` / `LOG_VERB` / `LOG_INFO` / `LOG_WARN` / `LOG_CRIT` to `QB_LOG_*` because the
  unprefixed spellings — three of which are also POSIX `<syslog.h>` names — reached every consumer
  of this module's umbrella header and silently replaced a consumer's own. qb still defines the
  unprefixed names as `#ifndef`-guarded aliases, and that guard is exactly why these call sites had
  to move: a consumer who defines `LOG_INFO` first now keeps their definition, and this module's
  headers would otherwise have started logging through *it*.

- **BREAKING — the public include prefix is now `<qbm/pgsql/...>`** (was `<pgsql/...>`). Every consumer
  edits its `#include` lines: `#include <pgsql/pgsql.h>` becomes `#include <qbm/pgsql/pgsql.h>`. The CMake
  target is unchanged (`qbm::pgsql`), and so is the installed location `<prefix>/include/qbm/pgsql/`.
  The old spelling existed only because `qb_register_module` made this module's include root its
  PARENT directory — the superproject's `qbm/`, which does not exist in this repository at all — and
  mirrored it with `<prefix>/include/qbm` on the consumer's include path. That put the maximally
  generic top-level name `pgsql` in every consumer's include namespace. Now the module's own `src/`
  IS the include root and is copied verbatim to `<prefix>/include`, so `<qbm/pgsql/...>` is the same
  string in this tree and in an installed prefix, and the two cannot drift.
- **The source tree moved to `src/qbm/pgsql/`** — one pure `git mv`, 100 % rename detection, zero
  content change, so `git blame` and every line-numbered citation survive intact. The module's old inner `src/` is gone as a *level*, not as content: its 42 files now sit directly
  beside the umbrella they implement, so `pgsql.h`'s `./src/…` includes became `./…` and every header
  that used to install under `include/qbm/pgsql/src/` now installs directly under
  `include/qbm/pgsql/`. (The three `.inl` files this once described are **gone** — see *Removed*
  above; nothing named `.inl` ships in 3.0.)
  `tests/`, `readme/` and `scripts/` live BESIDE `src/`, never inside it, which is what
  makes a stray `#include <tests/fixture.h>` impossible rather than merely unlikely.
  The test suite now includes the shipped spelling instead of resolving `"../pgsql.h"` by string
  concatenation onto a `-I <mod>/tests` flag.
- **`project(qbm-pgsql VERSION ...)` is now `3.0.0`**, tracking `QB_FRAMEWORK_VERSION`. It had been
  left at `2.6.0` while the framework moved on. The module is not standalone-configurable (it calls
  `qb_register_module` / `qb_add_test`, which an installed qb does not ship), so its version can only
  ever mean "the qb this was built against" — and the structural breaks queued for 3.0.0 land hardest
  in the modules, where a package still claiming `2.6.0` would be actively misleading.
- **`scripts/doc-lint.sh` now validates the *value* of the `Verified-against:` markers**, not just
  their presence. It previously checked only that the marker existed, which is how every page in this
  module sat at `qb 2.6.0` across two version bumps unnoticed. The expected version is read from
  `project(qbm-pgsql VERSION ...)` — the one authoritative version available when this repo is checked
  out alone, as it is in its own CI — and cross-checked against `QB_FRAMEWORK_VERSION` whenever a qb
  tree is reachable. A version it cannot determine is a hard stop, never a skip.

## [2.6.0] - 2026-08-02

Aligned with the qb 2.6.0 framework release.

### Changed

- Test suite restructured into tiered `unit/` / `system/` / `integration/` / `benchmark/` directories.

### Fixed

- Reconnect after a failed transaction no longer surfaces a stale `55P02`.
- Empty `bytea` values round-trip as an empty buffer instead of being decoded as NULL.

### Documentation

- Narrative and reference docs overhauled; every page carries code-verified `src:` citations enforced by
  `scripts/doc-lint.sh`.

## [2.0.0]

Aligns qbm-pgsql with the qb 2.0 framework (C++20 baseline) and hardens the PostgreSQL wire-protocol paths.

### Changed

- Time handling migrated to the canonical chrono model: connect, statement, and transaction timeouts are
  `qb::duration`; the `timestamptz` type maps to `qb::wall_time` (OID 1184, integer-microsecond
  round-tripping). The PostgreSQL wire epoch (microseconds since 2000-01-01, day counts, tz offsets) is kept
  native by design. The retired `qb::Timestamp` / `qb::Duration` types are gone.
- Adapted to the qb C++20 baseline (`QB_CXX_STANDARD=20`, optional 23).

### Fixed

- Uninitialized column count on a malformed `RowDescription`.
- Undefined behavior passing a plain `char` to `std::isspace` / `std::isdigit`.
- `QueryParams` forwarding constructor no longer hijacks copy/move.
- Removed an uncompilable success-only `prepare()` overload and dead, never-compiled tuple-conversion files.
- All queued queries now fail on disconnect, so no coroutine awaiter hangs.
- The connection-deadline timer is owned by the connection and cannot outlive the `Database`.

### Security

- Contain handler exceptions at the `noexcept` `onMessage` boundary (pre-authentication denial-of-service).
- Reject a `PARSE` with more than 32767 parameter types (Bind/Parse symmetry).
- Drop the connection via `not_ok()` on a malformed frame instead of attempting a reconnect.
- Fixed a heap over-read in the timestamp binary decoder for 9–11 byte fields.

[Unreleased]: https://github.com/isndev/qbm-pgsql/compare/v3.3.0...HEAD
[3.3.0]: https://github.com/isndev/qbm-pgsql/compare/v3.2.1...v3.3.0
[3.2.1]: https://github.com/isndev/qbm-pgsql/compare/v3.2.0...v3.2.1
[3.2.0]: https://github.com/isndev/qbm-pgsql/compare/v3.1.0...v3.2.0
[3.1.0]: https://github.com/isndev/qbm-pgsql/compare/v3.0.1...v3.1.0
[3.0.1]: https://github.com/isndev/qbm-pgsql/compare/v3.0.0...v3.0.1
[3.0.0]: https://github.com/isndev/qbm-pgsql/compare/v2.6.0...v3.0.0
[2.6.0]: https://github.com/isndev/qbm-pgsql/releases/tag/v2.6.0
