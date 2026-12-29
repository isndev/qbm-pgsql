# Changelog

All notable changes to the qbm-pgsql module are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the module tracks the qb framework's
[Semantic Versioning](https://semver.org/). Framework-wide policy is in the qb
[VERSIONING](https://github.com/isndev/qb/blob/main/VERSIONING.md) document.

## [Unreleased]

### Added

- **`Reply<T>::error()` on an rvalue gives the error away, as `result()` does the value (Huly QB-1284).** On a reply
  that is not const and is a temporary or given by `std::move`, `error()` now returns an `error::db_error` by value:
  `auto const &e = (co_await db.execute(sql)).error();` keeps the error alive, where 3.3.0 left a dangling reference. A
  const temporary gives a copy (Huly QB-1472). On a reply that has a name it is the `const &` it was: copy the error to
  keep it. The strings move and the server's fields stay shared. With MSVC the exception's text may be copied with
  `malloc` even on a move. If that copy fails, a client error reads `Unknown exception`, and a server's message still
  comes from the shared fields. `&Reply<T>::error` names two functions now: name the type of the pointer.

- **`connection_options::channel_binding` and `require_auth`, on libpq's model (Huly QB-1283).** Two new fields say how
  the client may authenticate. `channel_binding` is an enumeration, `channel_binding_mode`, `prefer` by default.
  `require_auth` is a string, empty by default: any method is accepted, as in 3.3.0. When a connection is attempted, an
  invalid value (one cast into the enumeration, an unknown method, a mixed or repeated list) ends the attempt before
  anything is sent, and a request of the server that a field forbids ends it before the client answers. The connection
  is then `down` with `handshake_refused`, it is not retried, and `error()` names the option, its value and, for a
  request, what the server asked. In a connection string, an invalid value makes the connect form answer `false` and
  changes no state (see Changed). Test what `connect()` answers. The next entries and `readme/connection.md` give the
  details.

- **`channel_binding` is `disable`, `prefer` or `require` (Huly QB-1283).** `disable` never binds: the client uses
  SCRAM-SHA-256. It is the way to authenticate with SCRAM over TLS where the server's certificate gives no end-point
  hash (an Ed25519 certificate). `prefer`, the default in every build, binds when the server offers SCRAM-SHA-256-PLUS
  over TLS; in a build without TLS it binds nothing. `require` refuses the session unless SCRAM-SHA-256-PLUS completes
  with a binding. A cleartext or MD5 password request, SCRAM without -PLUS, or an `AuthenticationOk` with no SASL
  exchange is then refused before it is answered. On a link that is not TLS, `require` refuses `connect()` before
  anything is sent. In a build without TLS the refusal names the build.

- **`require_auth` is a list of the methods the client accepts (Huly QB-1283).** The list is comma-separated, with
  libpq's names: `password` (cleartext), `md5`, `scram-sha-256`, `gss`, `sspi`, `oauth` and `none` (the server asks for
  no authentication). `!md5` accepts every method but that one. The two forms do not mix, no method appears twice, and
  spaces around the commas are ignored. A SASL request counts as `scram-sha-256` when the server offers a SCRAM
  mechanism, else as `oauth` when it offers OAUTHBEARER. One that offers neither is refused as a method the client does
  not implement, whatever the list says. `gss`, `sspi` and `oauth` may be listed, but this client does not implement
  them and refuses them all the same. 3.3.0 has no option that forbids a cleartext or an MD5 password request.

- **`connection_options` has two more fields, at its end (Huly QB-1283).** `channel_binding` and `require_auth` come
  after `keepalive_idle`. No field of 3.3.0 moves, and a positional aggregate initialisation of its fields compiles as
  it did. A structured binding must name every field, so one written for the fourteen fields of 3.3.0 no longer
  compiles: add a name for `channel_binding` and one for `require_auth` at its end.

- **A connection string carries `channel_binding`, `require_auth` and `ssl_verify` (Huly QB-1283).** They follow the
  database, as libpq's URI parameters do: `...[database]?channel_binding=require&require_auth=scram-sha-256`.
  `ssl_verify` is `none` or `full`. `connection_options::parse()` reads them, and so does every connect form that takes
  a string. An unknown parameter, a value that is not one, a parameter given twice or any other text after the database
  is refused, and the refusal names it. The other options (`connect_timeout`, the TLS files, the keepalive) are set on
  the struct.

- **An adoption and a retry run take their options as a struct (Huly QB-1283).** `connect(connection_options, raw_io)`
  and `connect_with_retry(connection_options, policy)` need no connection string. A connect form given options, as a
  string or a struct, replaces the options of the `Database`, but for the keepalive that `enable_keepalive()` set (see
  Fixed): `connect(dsn)` after `connect(options)` keeps nothing of the earlier ones. When they are replaced is said
  under Changed.

- **A prepared statement whose cached plan went stale is re-prepared, and the execution whose Bind it refused retried
  once outside a transaction block (Huly QB-114).** A DDL that changes the result columns of a statement (a column added
  under a `SELECT *`, a column widened from `int` to `bigint`) makes PostgreSQL refuse every later execution with
  SQLSTATE 0A000, `cached plan must not change result type`. In 3.3.0 that error came back until a `DEALLOCATE` in SQL
  or a new connection. The client now re-prepares the statement, in one round trip, and runs the execution once more:
  the caller sees its result only. If the statement cannot be prepared again, the execution fails with that error. The
  unnamed statement of `query(sql, args...)` is parsed at every call and is not concerned.

- **Inside a block a stale plan is the caller's error, and the statement is re-prepared once the block is live again
  (Huly QB-114).** The 0A000 reaches the caller, because the block is aborted. The first execution after the `ROLLBACK`,
  or after a `ROLLBACK TO SAVEPOINT`, re-prepares the statement first. One sent while the block is still failed gets the
  server's 25P02. A 0A000 raised by the execution itself, such as a function that runs a SQL-level `EXECUTE` of a
  statement whose table changed, is always the caller's error: nothing is run again or re-prepared. See
  `readme/queries.md`.

- **`stats().prepared_replans` counts the re-preparations (Huly QB-114).** `<qbm/pgsql/metrics.h>` exports it as
  `qb_pgsql_prepared_replans_total`. It counts each re-preparation sent, one that fails included. An execution that was
  retried is one query, counted and reported once. The field is the last of `qb::pg::stats`, and a positional
  initialiser of 3.3.0's twelve members gives each what it gave. A structured binding must name every member, so one
  written for those twelve no longer compiles: add a name for `prepared_replans` at its end.

- **`in_failed_transaction()` and `last_transaction_failed()` say what became of a block (Huly QB-1283).** Both are new.
  The first is true while the connection's block is failed: PostgreSQL then refuses with 25P02 every statement but the
  end of the block and a ROLLBACK TO SAVEPOINT, which can recover it. The second is true when the last block ended
  against the statement meant to commit it: a COMMIT answered with ROLLBACK, or a COMMIT that failed. A ROLLBACK that
  the program sends and the server accepts is no failure. A BEGIN and a session's end clear it.

- **`long` and `long long` both bind and read, on every platform (Huly QB-1284).** 3.3.0 mapped only the one that is
  `int64_t`: a program that wrote `long long` compiled on macOS and Windows and not on Linux, one that wrote `long` the
  reverse. Both now work on every platform, alone, in an optional and in an array: `integer` for the four octets of a
  `long` on Windows, `bigint` for eight. What was mapped is unchanged, and no other type is added: `signed char` still
  does not compile.

### Changed

- **`disconnect()` lets nothing of a callback out (Huly QB-1307).** Called outside a callback on a ready
  connection, `disconnect()` fails the query in flight first. What that query's error callback threw left
  `disconnect()`: a cleanup function declared `noexcept`, or a destructor, ended the process. It is now contained
  and logged where it is thrown, as what a callback of the queued work throws is, and as both are when a link is
  lost; the callbacks of the queued work, silent until now, are logged too. The order is unchanged: the query in
  flight, then the queued work, each told once; then the link is dropped and the hooks told. `disconnect()` keeps its
  declaration and is not `noexcept`: it promises nothing for an allocation it is refused itself. A program that
  caught a callback's exception around `disconnect()` handles it in the callback.

- **What a fluent `.error()` callback throws is logged (Huly QB-1307).** It was contained in silence: the chain had
  failed already, and nothing told that its callback had not run to its end. It is still contained, and the log says
  what was thrown, at the warning level.

- **`connect_timeout` bounds one attempt whole, up to ready (Huly QB-1307).** The transport and the handshake each
  had the whole deadline: an attempt could last twice its `connect_timeout`. They now share one clock with the wait
  for the previous link's end -- an attempt begun under a callback of the connection --, started when the attempt is
  accepted -- the `co_await` of `connect()` or of an adoption, the start of each attempt of a run -- and never
  started again: a step has what the steps before it left. It holds for `connection_options::connect_timeout`,
  `connect(timeout)` and a `RetryPolicy`'s `connect_timeout`; zero or less there still means the connection's own,
  else 10 s. A wait the deadline ends is over, whatever holds the link then. A program that counted on a handshake
  having its whole deadline after a slow transport raises `connect_timeout`.

- **A connect form given options keeps them until its attempt begins (Huly QB-1307).** `connect(dsn)`,
  `connect(options)` and the two forms that adopt a transport wrote their options into the connection when they were
  called. Two calls made, then awaited, both ran under the options of the second: a transport could be adopted under
  the options of another session. The call now owns its options, and its transport, until the `co_await`, which
  installs them as its attempt begins; a call that is never awaited changes nothing. An adoption made on a connection
  that is ready or in progress is refused at the call: its transport is closed there, and it answers `false` whenever
  it is awaited, a `disconnect()` in between included. A string refused while a connection is in progress is logged,
  and leaves `error()` to that attempt. To set options without connecting, give them to the constructor.

- **A reply that is a temporary gives its payload by value (Huly QB-1307).** `for (auto const &row : (co_await
  db.execute(sql)).result())` read the rows of a reply that the statement had destroyed, in 3.3.0 too. `result()` and
  `operator*` of a temporary reply now return the `T` itself, moved out, as `error()` does. A const temporary gives a
  copy (Huly QB-1472): name the reply to read a `T` that has none. A reply that has a name lends it as before, and
  `result()` reads a const one too. `T &&rows = std::move(reply).result();` keeps a value of its own, and the reply has
  given its payload up. The type of a pointer to `result()` has changed.

- **A text read from a message is copied once with GCC 13 too (Huly QB-1284).** Each text of a message -- an error's fields,
  a notice's, a command's tag, a column in text format -- was assigned from the buffer's iterators. libstdc++ before 14
  makes a second string of them and copies it: two allocations and two copies for each text past 15 octets, in 3.3.0 too.
  It is assigned by address: one of each with every library.

- **A statement takes the buffers its parameters were written in.** A statement with parameters makes two allocations
  and two copies fewer: it takes the bytes and the types from the serializer instead of a copy of them. On a
  `ParamSerializer` that is not const and is a temporary or given by `std::move`, `params_buffer()` and `param_types()`
  now return the vector itself and leave the serializer without it. On any other they return a `const &`, as before. The
  `-Wstringop-overread` that g++ 13 reported on that copy is gone.

- **A number is read from a text column only when the whole text is one (Huly QB-1339).** `as<int>()` and the other
  number types read the number a text began with and dropped the rest: `12.75` gave 12, `2026-12-26` gave 2026, `1e+20`
  gave 1, the address `10.0.0.1` gave 10. They throw `error::client_error` now, as a binary column of another type does.
  Every column of `query(sql)` or `execute(sql)` without parameters comes as text. Blanks around the number are read, a
  `char(n)` column's among them. If you relied on the cut, say it in SQL: `trunc(price)::int`, `avg(n)::int`.

- **A binary column is read as a type that holds its values, or refused (Huly QB-1307).** A prepared statement and
  `query(sql, args...)` receive numbers, times, `uuid`, `jsonb` and arrays in binary. `as<T>()` read their octets whatever the
  column was: `sum(bigint)` is a `numeric`, and 5 read as an `int64_t` was 281474976710656. It now throws
  `error::field_type_mismatch`, which names the column and its type; so does an array for the type of its elements. Cast the
  column in the query (`sum(n)::bigint`), or read it as the type it has. `readme/types.md` lists the columns each type reads.
  `std::string` and the vectors of octets still read any column's octets, a `qb::uuid` a `bytea` of sixteen, a `qb::json` one
  that holds its text. `error::field_type_mismatch` is an `error::client_error` now: what 3.3.0 threw for a `float` or a
  `double` asked of a column that is no number is still caught.

- **A parameter is written where it is sent (Huly QB-1336).** The value of each parameter, and each element of an array,
  went through a buffer of its own, which was then copied. The module's types now write into the statement's buffer. On
  an Apple M4 Pro, encoding five scalars takes 485 instructions against 5528 in 3.3.0, and an array of 1000 `int4`
  takes 2615 against 1.13 million. The bytes sent are the same. `NOTIFY` builds its statement in one string. A
  `TypeConverter` a program writes for a type of its own is still given an empty buffer.

- **A field is read in one walk to its row (Huly QB-1337).** `as<T>()` asked for the NULL, then for the bytes, and each
  question checked the row and the column again. An `int4` field is read in 4.1 ns on an Apple M4 Pro, against
  10.5 ns in 3.3.0, with the check of the column's type that this version adds. What it throws is the same.

- **A number is read, and an array written as JSON, by shorter code (Huly QB-1452).** The read of a fixed width is in
  the header, and the error a conversion may throw is built outside the path of one that succeeds. `results.json()`
  writes the elements of an array in one loop, whatever its dimensions. With MSVC on an Intel Core i9-12900K, decoding
  an `int4` takes 0.63 ns against 1.03 ns in 3.3.0, an `int4[]` of 1000 elements 1.67 µs against 1.92 µs, and a row
  with an `int4[]` of 32 elements is written in 520 ns against 645 ns. No value, no text and no error changes.

- **The message of a prepared execution is asked for once (Huly QB-1326).** Bind, Execute and Sync are written in one
  buffer whose size is known before the first byte: on an Apple M4 Pro, 0.14 µs for three parameters and eight
  columns, against 0.29 µs in 3.3.0, and 0.29 µs against 3.3 µs with a text of 4 KiB and forty columns. A message made
  of several texts no longer moves what it holds at each of them.

- **Move exception specifications reflect the stored types (Huly QB-1284).** The move constructor of
  `detail::PreparedStorage` can throw if construction of its empty list fails. Its move assignment stays `noexcept`.
  The move constructor and move assignment of `detail::pg_awaiter<T, Operation>` follow `Operation`. The statement
  awaiters that hold `std::function` still move without throwing.

- **`error::db_error::what()` now overrides `std::runtime_error::what()` (Huly QB-1284).** For a server error
  it reads the message in the shared server fields. Copies keep that message even when copying the exception
  text fails. Client errors still use the base exception's text and the exception specification is unchanged.

- **`Reply::_err` holds an error only where there is one (Huly QB-1284).** The member a program could read beside
  `error()` is a `std::optional<error::db_error>`: `r._err.code` no longer compiles. `r.error().code` reads what it did.

- **A callable given by name is copied (Huly QB-1284).** In 3.3.0, `begin`, `savepoint`, `execute`, `prepare`, `then`,
  `success`, `error`, `execute_file`, `prepare_file`, `notify` and the subscription error callbacks kept references
  to named callbacks. `with_transaction` kept a reference even to a temporary. They now own their callables.
  A const name is called as const. If a copy throws, the call propagates the exception and queues nothing.
  A callback destructor that throws when its statement ends terminates the program.

  The statement owns its callback until it has been called: a temporary is moved in, one given by name is copied, and
  `std::ref(callback)` shares yours, to be kept alive until it has been called. A name whose copy may not be the same
  callable does not compile, and the message says what to write. `std::move(callback)` or `std::ref(callback)` for a
  type that does not copy, a `std::function`, a `mutable` lambda with a capture or an object whose call operator is
  not const; `std::ref(callback)` for a polymorphic class that is not `final`, a CRTP base or a class that shares
  itself.

  As in 3.3.0, `listen`, `unlisten` and `unlisten_all` always copy a named success callback as `std::decay_t`, without
  its const qualification. Move a success callback that cannot be copied or share it with `std::ref(callback)`. Their
  error callbacks follow the rule for `execute`.

- **A callable with state of its own no longer shares it with the caller's object (Huly QB-1307).** In 3.3.0 the
  statement could change a named object's state. A name whose call can change it is now refused where the
  compiler can tell. State hidden in a capture or a `mutable` member can still be copied. Use `std::ref(callback)`
  to keep that state in the original object.

- **A named callable whose copy does not compile is given by `std::move` or `std::ref` (Huly QB-1307).** A name
  that 3.3.0 took by reference now needs a usable copy. This includes a closure holding a
  `std::vector<std::unique_ptr<T>>`, whose declared copy fails when instantiated. Write
  `db.execute(sql, std::move(cb))` or `db.execute(sql, std::ref(cb))`.

- **A transaction body the frame cannot own requires explicit sharing (Huly QB-1307).** In 3.3.0 the unit
  could outlive the body it referenced. The unit now owns its body until it has ended.
  `with_transaction` also refuses a body its coroutine frame cannot align, copy or move. Name it and give
  `std::ref(name)`. Even a moved polymorphic class that is not `final` or a moved CRTP base is refused because moving
  through a base reference would take only the base. Share the object or pass the complete final class. A function
  given by name stays a function reference. The call that makes the unit propagates exceptions from the copy or move.
  Keep a shared body and what it reads alive until the unit completes or is destroyed. A view into an owned body
  expires with the unit.

- **A file form and a notification report the file or the channel, nothing else (Huly QB-1284).** `execute_file`,
  `prepare_file`, `notify`, `listen` and `unlisten` call their error callback, and throw their own error, for a file
  that cannot be read or a channel that is refused. When a callable throws as it is copied or moved, that exception
  propagates as it is and no callback is called for it. The file forms of 3.3.0 report it as `Error reading SQL file`
  and call the error callback.

- **A PostgreSQL message is copied once, when it is whole (Huly QB-1283, QB-1410).** The client checks a message against
  the connection's limit as soon as its header arrives, then copies it when its last byte is there. 3.3.0 copied what
  each read brought into a buffer that grew: a large message now takes one allocation of its size. A handler can retain
  the message after the next read. A message whose tag is not assigned is an unknown message, whatever the value of the
  tag.

- **A message over the limit is refused at its header, with its reason (Huly QB-1330).** The limit is qb-io's
  `max_message_size()`, whatever the program's own class declares under that name. 3.3.0 read it once the whole message
  had arrived. Two bounds are asked before it, whatever it is: the protocol's, a length from 4 octets to 256 MiB, and a
  start-up's, before `AuthenticationOk` (Huly QB-1378). A length outside them ends the link as a protocol error. Past
  them, a size over the limit is qb-io's to refuse: it ends the link with `message_too_large`. After a single
  `connect()` the connection's `down_reason` is `protocol` for the three; a `connect_with_retry()` run that spends its
  attempts on them ends with `retries_exhausted`. Raise the limit before a larger message begins: raised after the
  header, it no longer saves that message.

- **Rebuild users of the PostgreSQL client (Huly QB-1283).** The layout of its classes changes, so everything compiled
  against the headers of 3.3.0 must be compiled again. `qb::pg::connection_options` has two more fields, and
  `qb::pg::tcp::database` is larger. Both sizes depend on the compiler, its library and the build options: a program
  that reserves room for one uses `sizeof`, not a number written for 3.3.0.

- **`with_transaction`'s refusal at its entry has words true wherever it is given (Huly QB-1283).** Its `client_error`
  now reads `with_transaction: a transaction block is open, being begun or being rolled back on this connection; units
  do not nest (a SAVEPOINT inside a unit); after a deadline, retry once the abandoned block has ended -- with the
  session, should the server refuse its ROLLBACK`. 3.3.0 gave `with_transaction: connection already in a transaction
  block; nested transactions are not supported (...)`. A program that matched those words matches none now. The type is
  the same. The refusal is also given while the BEGIN of a unit or of a stream is queued, so a retry made right after
  the caller's own unit was destroyed can meet it.

- **`message_tag`'s underlying type is `int` with every compiler (Huly QB-1391).** This is for code that converts a
  `qb::pg::detail::message_tag`, such as `message::tag()`. 3.3.0 left the type to the compiler: `unsigned int` with g++
  and clang, `int` with MSVC. `unsigned{msg.tag()}` compiled with g++ and clang. It is a narrowing now: clang refuses
  it, and g++ warns. Write `static_cast<unsigned>(msg.tag())`.

- **A stream whose block ended before it is told so by the client (Huly QB-1283).** When the client saw the block of its
  cursor end, `query_stream()` does not send its DECLARE or FETCH. It fails with SQLSTATE `34000`, severity `ERROR`, and
  `query_stream: the block of this stream's cursor "<name>" ended before the stream did -- nothing more of the stream
  was sent; <N> row(s) delivered`. `server_fields()` is null. In 3.3.0 such a FETCH got the server's own `34000`, with
  its fields. Such a DECLARE got the server's `25P01`, or succeeded in a block that another coroutine had begun since. A
  program that matched `25P01` for a stream matches `34000` now.

- **A COMMIT that PostgreSQL answers with ROLLBACK is a failure, SQLSTATE 25P02 (Huly QB-1283).** The transaction had
  failed, and nothing of it was committed. 3.3.0 answered ok. This is for `co_await db.commit()` after a failed
  statement, for COMMIT, END and PREPARE TRANSACTION by `execute()` or by a prepared statement's name, for a block's own
  COMMIT and for the streams' shared block. A `with_transaction` whose body returns normally with its transaction still
  failed on the server sends ROLLBACK, and answers 25P02: `with_transaction: the transaction had failed (a statement of
  the body failed and the body went on): it was rolled back, nothing of it committed`. A program that relied on the ok
  handles the 25P02. Test every reply of a body all the same: after a statement that the client itself refused, or an
  error undone by a ROLLBACK TO SAVEPOINT, the transaction still commits.

- **A connection string's characters, and a connect form given one it refuses (Huly QB-1283).** A `=` in the user or the
  password is sent as written. 3.3.0 dropped it, so a password that ends in `=` was not the one sent. A socket's path
  that begins with `/` keeps its `=` too, with or without credentials before it. White space before the `]` is stripped,
  as in 3.3.0. A string has no escaping: `readme/connection.md` lists the characters that the user, the password and the
  database cannot carry. Set such a value on the fields of `connection_options`. The next entries say what is refused,
  and how.

- **A connection string that 3.3.0 read in part is refused, and the refusal names the place (Huly QB-1283).** These are
  refused: a `=` before the `]` that does not end the alias and is not in the user, the password or a socket's path; a
  `?` in the host and port or inside the brackets; a host with no `[database]` after it; a `[database]` with no `]`.
  3.3.0 accepted them. It dropped the `=` (`tcp://h=1:5432[db]` named the host `h1`), kept the `?` in the address or in
  the database's name, and dropped the host or the database's name in the last two.

- **An IPv6 address in a connection string is written without brackets, its port last (Huly QB-1283).**
  `tcp://u:p@::1:5432[db]` is the form that connects, in 3.3.0 and now. `[::1]:5432[db]` and `[::1][db]` are refused,
  and the refusal names that form. 3.3.0 read `::1` as the database and connected nowhere. Always write the port, from 1
  to 65535: what follows the last `:` is read as the port. `::1[db]` is refused, because what is left is no address. An
  address whose last group is a decimal number is not refused when what is left is an address too:
  `2001:db8::1:5432[db]` is read as `2001:db8::1`, port 5432.

- **`ssl_verify=full` on a type that makes no TLS is refused before any link (Huly QB-1283).** This covers
  `tcp::database` and a Unix socket, for the string's parameter and the struct's field alike, as
  `channel_binding=require` does. The refusal names the TLS type to use, `tcp::ssl::database`. 3.3.0 ignored the field
  there (see Security).

- **A connect form given a string it refuses answers `false` and throws nothing (Huly QB-1283).** `connect(dsn)`,
  `connect(dsn, raw_io)` and `connect_with_retry(dsn, policy)` answer `false` at once, and `error()` names the refusal
  (`invalid connection string` alone when no `://` follows the scheme). 3.3.0 let the parser's exception out when the
  connection was idle or down. On a ready connection the session and `error()` are left as they are, and the refusal is
  logged. `connection_options::parse()`, the `_pg` literal and the constructors that take a string, of a `database` and
  of the notify consumers, still throw. A string that a constructor took in 3.3.0 can throw there now: one with
  `?sslmode=require`, or `postgresql://user:password@host:5432/db`, the form that constructor's comment gave, whose host
  and database were dropped. Write `tcp://user:password@host:port[database]`. A program that caught the exception around
  a connect form tests the answer instead.

- **Each `co_await` of a `connect()` kept in a variable answers of the connection as it is then (Huly QB-1342).** In
  3.3.0 a second `co_await` on a ready connection could answer `false`, from the attempt of the first. It is `true` now
  on a ready connection, for a form with options only when the session was made under equal ones. On a connection that
  is idle or down each `co_await` makes an attempt, under the options its call was given. A form with options made while
  another connection, handshake or run is in progress cannot apply them: it is refused there, and answers `false` at
  each `co_await` until one finds the connection ready. 3.3.0 answered `true` there, under the other call's options. A
  transport given to `connect(dsn, raw_io)` serves one `co_await`; the next answers `false`.

- **A connection string, `connect()` on a ready connection, and SCRAM-SHA-256-PLUS on a link that is not TLS: three
  behaviours that differ from 3.3.0 (Huly QB-1283).** Any text after the database in a connection string is refused, and
  named, but for white space and the parameters `channel_binding`, `require_auth` and `ssl_verify`. 3.3.0 accepted and
  ignored every character there. `connect()` with options on a ready connection no longer answers `true` whatever the
  options are: see the next entry. SCRAM-SHA-256-PLUS offered on a link that is not TLS is refused, whatever else the
  server offers, as libpq does. The text begins with `the server offers SCRAM-SHA-256-PLUS on a connection that is not
  TLS`, unless `require_auth` does not accept SCRAM or the build has no OpenSSL: the refusal then says that. 3.3.0 used
  SCRAM-SHA-256 when it was offered beside it.

- **`connect()` on a ready connection answers `true` only under equal options (Huly QB-1283).** This is for the forms
  that carry options, a struct or a string, `connect_with_retry()` included. Under other options they answer `false`,
  the session is left as it is, and the field that differs is logged. 3.3.0 answered `true` and kept the session's
  options, `ssl_verify` included. The options compared are those the session's connect was given; the keepalive may also
  be the one that `enable_keepalive()` set since. The alias does not count, `socket` and `unix` are one, and
  `require_auth` is compared as the list it parses to. To change the options, call `disconnect()` first. The forms
  without options still answer `true`. A form given a transport (`raw_io`) answers `false` on a ready connection and
  closes that transport, as in 3.3.0.

- **A `Database` that ends its connection keeps no half-closed descriptor (qb-io, Huly QB-1270).** In 3.3.0 a
  `disconnect()` shut the sending side down, and the object kept the descriptor until it was destroyed or connected
  again. The descriptor now leaves the object when its teardown completes. The thread's loop sends the FIN, so the
  server sees the end at once and the backend leaves `pg_stat_activity`, as before. It closes the descriptor on the
  server's EOF, on a socket error or at qb-io's close bound (2 s by default). The change is qb-io's and is described in
  qb's CHANGELOG.

- **The SCRAM exchange belongs to one connection and keeps the protocol's order (Huly QB-1286).**
  `scram_authenticated()` and `used_channel_binding()` describe the current link's exchange once it has finished, and
  read `false` when there is no link. Each authentication message is accepted only where that exchange expects it. A
  request that has no place where it comes fails the attempt, and nothing is sent for it. `AuthenticationOk` is accepted
  once the exchange begun on the link has finished. The server-first message is read as RFC 5802 writes it. A final
  message that carries `e=` is refused with the server's value in the text. Before `AuthenticationOk`, what
  `require_auth` says is read first: a method it does not accept is a refusal, which no attempt follows, even where the
  request has no place. After `AuthenticationOk`, any request is a protocol violation. See `readme/connection.md`.

- **A connection's start-up reads the start-up's messages, and no other (Huly QB-1286).** As in libpq, any other message
  fails the attempt, and nothing of it is applied. `error()` names its type:
  `a CommandComplete before AuthenticationOk: a protocol violation`. A ReadyForQuery before `AuthenticationOk` fails the
  attempt when it arrives, not at the attempt's deadline. A NegotiateProtocolVersion is read as the next entry says. An
  `on_notice` handler hears the notices that follow `AuthenticationOk`. A notification received there (a login event
  trigger that listens, from PostgreSQL 17 on) is delivered once the session is ready. `readme/connection.md` lists the
  messages.

- **The start-up answers, bounds and refuses the server's messages as libpq does (Huly QB-1378).** A server that asks
  again for the cleartext password, as PAM does, receives the same one. Any other request after an answer fails the
  attempt. Before `AuthenticationOk`, a message over 2,000 octets, or 30,000 for an error, fails it from its header. An
  authentication request cut short, or an MD5 salt under four octets, is a protocol violation. SCRAM asked of a client
  with no password is refused, with that reason. A NegotiateProtocolVersion that names only `_pq_.` options the program
  gave with `set_startup_option()` is accepted: the session goes on without them, and the log warns. Any other fails the
  attempt: one that names nothing or anything else, whose last name lacks its null byte, that holds less or more than
  the names it counts, or comes twice or after `AuthenticationOk` (Huly QB-1440). 3.3.0 ignored them all.

- **A reconnection run ends on a verdict of authentication (Huly QB-1286).** The verdict is the server's (SQLSTATE class
  28, 3D000). It is this connection's, when the link did not finish the exchange its options require or, by what it
  offers, cannot. It is the application's, when the hook installed with `set_handshake()` refuses the session. Anything
  else is one more attempt, as the policy allows: a link refused or lost, a certificate the client refuses, a busy
  server (53300, 57P03), a message the protocol does not allow where it comes.

### Fixed

- **A column is read by its name as by its position (Huly QB-1472).** `row["d"].to(day)` and `row.to({"d"}, day)` threw
  an `error::db_error` in 3.3.0 for a type such as `qb::date`, when the column was in binary format, a prepared
  statement's. They now read what `as<T>()` reads, with the same errors: `error::value_is_null` for a NULL that the
  target cannot hold, `error::field_type_mismatch` for a column of another type.

- **A `qb::date` read from a text checks all of it (Huly QB-1472).** A date may be read from the text of a timestamp:
  its day is taken. What follows the day must now be a time, a zone, ` BC`, or nothing: `2024-03-15 25:00:00` and
  `2024-03-15 12:34:56+01x` throw `error::client_error`. The blanks that a `char(n)` column adds are passed over, behind
  ` BC` too.

- **A `qb::time_of_day_tz` written as text keeps the seconds of its offset (Huly QB-1472).** The elements of an array
  parameter are written so. In 3.3.0 the offset `-00:00:01` was written `+00:00`.

- **The connection strings `tcp:` and `tcp:/` are refused (Huly QB-1472).** The error is `invalid connection string`, as
  for `tcp:x`. 3.3.0 accepted them, without a host.

- **`rows_affected()` is the count of the last command that has one (Huly QB-1477).** Several commands may be sent as
  one text. In 3.3.0 a command without a count whose name has two words, `CREATE TABLE`, put the count of the `UPDATE`
  before it back to 0. It leaves it now, as `COMMIT` always did.

- **`row[-1]` throws, and `empty()` answers for a field and for a row (Huly QB-1477).** A negative index throws
  `std::out_of_range`, as `row[row.size()]` does; 3.3.0 returned a field of no column. `field::empty()` was declared and
  never defined: a program that called it did not link. It is true of a value of zero bytes, false of a NULL.
  `row::empty()` is true of a row without a column, where it was always false.

- **`with_transaction` accepts the `Transaction &` that a callback receives (Huly QB-1406).** The unit runs on its
  connection. In 3.3.0 it used that object, which had ended with its statement. A unit first awaited once its connection
  is destroyed answers the refusal every statement gets then, and its body is never called (Huly QB-1439). 3.3.0 read
  the destroyed connection there.

- **`qb::protocol::pgsql<IO_>::reset()` forgets the message under way (Huly QB-1408).** In 3.3.0 it kept the part already
  read: a program that drives this class itself then read the next stream's first message as the end of the old one. The
  client does not use it so.

- **A callback may own the last reference to its connection, and end after its result (Huly QB-1351).** With
  `db->execute(sql, [db](auto &&...) { ... }, qb::pg::discard_error)` a connection lives as long as its last statement. In
  3.3.0 the callback ended inside the connection's own read, and the connection with it, which the read then used. What
  the connection was given now ends once its own calls on the stack are over: a callback told its result, a hook or a
  policy replaced or taken off, the sink or the source of a COPY. Told from the loop, it ends in the same pass, after the
  pass's other handlers, before what `qb::io::async::defer()` queued and before an `await()` made outside every callback
  returns. Told inside a call of the program's (`disconnect()`, an `execute()` that is refused, a setter), it ends as the
  last step of that call: such a call still returns a reference to the connection, so do not chain another one on it when
  the callback may have destroyed the connection. A callback whose type is trivially destructible, and an awaited
  statement, end as before. A database destroyed directly by one of its own callbacks stays undefined behaviour, as in
  3.3.0: let the callback own the last reference, or call `disconnect()` and destroy the database once the callback has
  returned. A Debug build stops there and says so (Huly QB-1363).

- **A text that holds a null byte is refused before it is sent, by its name (Huly QB-1284).** A null byte ends a text in
  PostgreSQL's protocol. A query, a statement's or a savepoint's name, a channel or a payload that holds one is not
  sent, and the session goes on; 3.3.0 sent most of them as they were. The operation fails with a `client_error` that
  says which text and where: `the statement's name holds a null byte, at offset 3: PostgreSQL ends a text there`. Two
  keep the refusal they had: a savepoint's name in the awaited forms (`invalid savepoint name`), and a name that no
  prepared statement has. In the user, the database, a startup option or a password sent as text, it refuses the
  connection, with a `connection_error`, and a reconnection run ends there. A parameter's value may hold null bytes, as
  before.

- **A message longer than its length can say is refused before it is sent (Huly QB-1307).** A message past 2 GiB fails
  its own operation, and the session goes on. The `std::length_error` of a parameter too long for its own length names
  it: `pgsql: parameter $3 is longer than a PostgreSQL message can say (2 GiB)`.

- **A coroutine type of the program may be destroyed at any moment of a query or of a `connect()`, its wake queued too
  (Huly QB-1292).** The module wakes the coroutine that waits by queuing it, and the loop resumes it later. A
  `qb::io::async::task` destroyed in between leaves the queue. A coroutine of another type stayed there, in 3.3.0 too,
  and the loop resumed freed memory. The wait now takes back the wake it queued, and only that one: a coroutine that
  goes on and queues itself keeps its own.

- **A connection that is refused memory answers (Huly QB-1284).** In 3.3.0, when an allocation was refused while a
  connection was being made, `connect()` never answered and the connection stayed `connecting` for good. A reconnection
  run stopped where it was, and an adopted transport stayed open. It is now an attempt that failed: `error()` names the
  memory, the policy's next attempt follows, and with none left the connection is `down` and `on_down` says so. Refused
  before the attempt begins, the call throws `std::bad_alloc` and the connection is as it was.

- **A refusal of memory is not read as a refusal of the server or of the string (Huly QB-1307).** With no memory to
  check the server's SCRAM signature, the attempt fails and the policy decides; 3.3.0 ended with `handshake_refused`,
  which no attempt follows. With no memory to read a connection string, the call throws `std::bad_alloc`; it does not
  answer `false`, as it does for a string it refuses. A gap marker or a NOTIFY that a `notify_co_consumer` has no memory
  to queue is a hole, which its stream tells later.

- **`socket://` connects, as `unix://` does (Huly QB-1283).** `socket:///tmp/.s.PGSQL.5432[db]`, the form the documents
  give, parsed in 3.3.0 and never connected: only `unix` did. The two spellings are now one wherever the client dials (a
  connection, a reconnection run, `cancel()`, `cancel_async()`) and where it compares options on a ready connection. By
  either, a path that begins with `/` keeps its `=` and its `:`, two of them included, as in
  `/cloudsql/project:region:instance/.s.PGSQL.5432`. `connection_options::schema` keeps the spelling the program wrote.

- **A TLS handshake that fails says why (Huly QB-1283).** `error()` read `connection / TLS handshake failed` for a server
  whose certificate the client refused (`ssl_verify=full`) as for a port nobody listens on, in 3.3.0 too. The reason that
  TLS gave now follows those words, where it gave one: `connection / TLS handshake failed: certificate verify failed:
  self-signed certificate`. A program that compares the whole text compares its beginning instead.

- **The keepalive `enable_keepalive()` asks for holds over a `connect()` given a string or options (Huly QB-1283).** Set
  before `connect(dsn)`, `connect(options)`, `connect_with_retry()` or an adoption given either, it was lost in 3.3.0:
  the options taken put their own keepalive in its place, none for a string. What `enable_keepalive()` set now holds for
  every later link, through a string and through options whose `keepalive_interval` is 0. Options with an interval above
  0 replace it, as in 3.3.0. An interval that came from options is not kept that way: the next string, or options
  without one, drop it. `enable_keepalive(0)` asks for none on later links; it does not turn off the keepalive of a live
  link.

- **A callable given by name is alive when its statement calls it (Huly QB-1284).** 3.3.0 kept a reference to it. A
  lambda `cb` declared in a function and given as `db.execute(sql, cb)` was dead when the answer came, if that function
  had returned by then (in an actor, almost every call). This was so for every callable of the callback API but the
  success callable of `listen`, `unlisten` and `unlisten_all`. `with_transaction` kept a reference to its body, a
  temporary included: a unit stored in a variable and awaited a statement later ran a closure that had ended. The
  statement and the unit now own their callables or refuse the call at compile time. With `std::ref(callback)`,
  the caller keeps the object alive until its last call or, for a transaction body, until the unit has ended.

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
  `{apple,banana}` replaces 3.3.0's `{"apple","banana"}`. The literal keeps array dimensions, bounds and SQL NULLs. This
  changes `text[]`, which comes in binary from a prepared statement and from `query(sql, args...)`. The client asks for
  `varchar[]` in text, in both versions: its column reads as the server writes it, as before.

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

- **A timestamp or a date is itself or an error, never another one (Huly QB-1284).** A `qb::wall_time` does not hold
  every timestamp PostgreSQL does: on Linux 3.3.0 read `'9999-12-31'::timestamptz` as the year 1816, and wrote it back
  as that. It read `infinity` as some finite date or threw a `std::runtime_error`, by the type and the format of the
  column. A value that the C++ type does not hold now throws `error::client_error`, which names the value and the way
  out (`column::text`, or `column::date` read as a `qb::date`, which holds the year 9999 on every platform), for a
  column, an array's element and an optional. So does a parameter that the wire format cannot carry. One past
  PostgreSQL's own range is still refused by the server. Years before the year 1 are written and read as PostgreSQL's
  (`0044-03-15 BC`).

- **A column reads the same from `query()` as from a prepared statement (Huly QB-1284).** `query(sql)` without arguments
  returns text; a prepared statement, and `query(sql, args...)`, return many types in binary. For what they could not
  read, 3.3.0's text converters answered a default or another value: `'infinity'::date` was 1970-01-01,
  `'0044-03-15 BC'` the year 44, `time '14:30:45.5'` five microseconds past the second, an `interval` its first number
  as seconds. Each now gives the binary form's value or throws `error::client_error`. A `bool`, a `uuid` or a hex
  `bytea` text that is not one throws it too, and so does a `date`, `time`, `timetz` or `numeric` binary value too short
  for its type. Not every byte of a malformed value is checked. An `interval` text is read as the entry on text
  intervals says.

- **A `time` is read as a `qb::time_of_day`, a `timetz` as a `qb::time_of_day_tz`, neither as the other (Huly QB-1307).** From
  `query()`, 3.3.0 dropped the offset of a `timetz` read as a `time_of_day`, and gave a `time` read as a `time_of_day_tz` the
  offset 0. From a prepared statement the first was a wrong time, and the second midnight. Both throw now:
  `error::client_error` from a text, `error::field_type_mismatch` from a binary column. Cast it in the query (`t::time`,
  `t::timetz`).

- **A value that cannot be converted throws an `error::db_error`, in binary as in text (Huly QB-1334).** The same value out
  of an `int`'s range threw `error::client_error` from `query()`, and a plain `std::runtime_error` from a prepared
  statement: a handler of the module's errors let the second through. So did a value too short for its type, and JSON that is
  malformed, in either form. Each is now an `error::client_error`, malformed JSON an `error::db_error` that is no
  `client_error`: a number that a `qb::jsonb` does not hold stays told apart from it. Both are still a `std::runtime_error`,
  with the same texts.

- **Every integer type reads every integer column (Huly QB-1307).** `int` alone did. An `int4` read as an `int64_t` threw
  `Buffer too small for bigint`, and read as a `short` it gave its two high octets. The value is now read whole, and a value
  the type cannot hold throws `std::runtime_error`. The elements of an array follow, and a `std::vector<double>` or
  `std::vector<float>` reads an array of any number.

- **`query(sql, args...)` reads its arguments when it is called (Huly QB-1307).** Its task kept references to them and read them
  when it was first resumed. A task kept, spawned or returned from a function sent the value of an object that had changed or
  ended. The task now owns the values, as every other form does. A conversion that throws throws from the call. Awaited in the
  expression that makes it, nothing changes.

- **A time of day reads as PostgreSQL reads it (Huly QB-1284).** In a `time`, `timetz` or timestamp text, a fraction of
  seven to nine digits is rounded to the microsecond (`12:00:00.123456789` was 12:02:03.456789). A negative field, a
  minute past 59, a second past 60 and a time past `24:00:00` throw `error::client_error`: `25:00:00` and `-1:00:00`
  were read as times. A second of 60 is the next minute's first, as PostgreSQL reads it.

- **`results.json()` writes every date PostgreSQL holds, as PostgreSQL does (Huly QB-1284).** This is for a column in
  binary format, a prepared statement's. 3.3.0 took a timestamp through `qb::wall_time`: on Linux one of `9999-12-31`
  was exported as one of 1816. The text is now made from the value itself: the real year past the clock's range,
  `infinity` and `-infinity`, and PostgreSQL's notation before the year 1. A `date` did not go through that clock, but
  its infinities and its years before 1 were wrong too: `0044-03-15 BC` was `-043-03-15`. Where 3.3.0 wrote the right
  date, the text is the same, but for the zeros that the entry on trailing zeros drops.

- **A SQL file is read octet for octet on every platform (Huly QB-1284).** The four commands that take a path opened it
  in text mode: Windows ended it at the first 0x1A octet and dropped the CR of each CRLF inside a string.

- **`execute(...).await()` reports the failure of the statement it covers, whatever that statement's callback queues
  after it (Huly QB-1283).** An execution of a prepared statement that the client does not know is refused inside
  `execute()`, nothing sent. When its error callback queued more work, the `await()` chained on that call answered ok in
  3.3.0. It now reports the refusal, as it does for the COMMIT of a block lost with its session, a refusal new in this
  version. The rest is as before: an `await()` reports its own work, never an earlier operation's.
  `db.execute(a, cb).execute(b, cb).await()` is two calls, so a refusal of `a` that its callback followed with more work
  is told to that callback only. So is a failure written while the loop runs, by a coroutine, a timer, a deferred call
  or a callback. A failure found with nothing queued is reported, as in 3.3.0.

- **A coroutine of the module resumed after its connection's destruction reads nothing of it (Huly QB-1283).** This is a
  coroutine that an answer or the session's end had handed to the scheduler before the connection was destroyed.
  `query_stream()` and `with_transaction` read the destroyed connection there in 3.3.0. They, and the receiver of a
  `notify_co_consumer`, now touch nothing of it. The unit or the stream is told
  `connection is not established; query rejected (the handle is disconnected)`, or that the outcome of its block is
  unknown (SQLSTATE 08007). A coroutine that still waits on the server when a live connection is destroyed is never
  resumed, as in 3.3.0: call `disconnect()` first when it must answer. See `readme/connection.md`.

- **A stream whose block ends before the streams end it is told how it ended, never ok for a block the streams did not
  see committed (Huly QB-1283).** The last stream out of the streams' own block sends its COMMIT, or a ROLLBACK when a
  stream of the block failed (see the next entry). Another coroutine may end that block first. While a stream has rows
  to fetch, any end the client sees, a COMMIT too, fails it with SQLSTATE 34000 at its next FETCH. After the last FETCH,
  the last stream out answers ok for a COMMIT, 34000 for a plain `ROLLBACK` or a failed end. For its session's end it
  answers `connection is not established; query rejected (the handle is disconnected)`, as in 3.3.0, or 08007 (outcome
  unknown) when that COMMIT was in flight. 3.3.0 sent its COMMIT on an idle session there, and answered ok.

- **The ok of a stream that is not the last one out says its rows were delivered (Huly QB-1283).** It does not say that
  the block was committed, as in 3.3.0. Streams that overlap on one connection share one block, which the last one out
  ends: that one is told a COMMIT that fails. When another stream of the block failed, the last one out sends ROLLBACK
  and may still answer ok for its own rows, as in 3.3.0. Test the reply of every stream. See `readme/queries.md`.

- **A COMMIT in flight when its session ends is told that its outcome is unknown (Huly QB-1283).** A COMMIT, END or
  PREPARE TRANSACTION whose answer was lost with the link or by a `disconnect()` may have run. Its own reply or error
  callback, the unit or the last stream is told SQLSTATE 08007 (`sqlstate::transaction_resolution_unknown`): `... the
  transaction may have been committed (its outcome is unknown)`, or `... the prepared transaction may exist on the
  server (its outcome is unknown)`. 3.3.0 said `database disconnected`. A blocking `await()` still reports that loss:
  read the statement's own reply. A COMMIT that had nothing to commit is told the loss alone. A program that must know
  reads its data, or ends the prepared transaction with COMMIT PREPARED or ROLLBACK PREPARED. A string that the server's
  FATAL answered is told that FATAL, and the next COMMIT is told the doubt. See `readme/transaction.md`.

- **The end of a block lost with its session is refused, never told ok (Huly QB-1283).** This is a block opened by
  `begin()` or by plain SQL. 3.3.0 sent the program's `commit()` on the next session and answered ok for rows never
  committed. The first string that would end a block before it opens one is now refused, once, and not sent. After a
  plain loss, a COMMIT is refused with a `connection_error`: `transaction block lost with its session; query rejected
  (nothing done in that block, the last one of the session, was committed)`. A ROLLBACK is sent and told ok. If a COMMIT
  or a PREPARE TRANSACTION of that block was in flight, the next end, a ROLLBACK included, is refused with SQLSTATE
  08007. A BEGIN answered first clears this. After a reconnection, begin the transaction again. `readme/transaction.md`
  says which strings are refused.

- **A unit of work acts on its own transaction, on the server's word: a failed COMMIT no longer ends another unit's
  transaction (Huly QB-1283).** 3.3.0 sent ROLLBACK after any failed COMMIT of `with_transaction`. A COMMIT that ran and
  failed (a deferred constraint, a serialization failure) has already ended the block. If another unit had begun on the
  connection meanwhile, that ROLLBACK ended its transaction, and its later statements were committed one by one. The
  unit now sends ROLLBACK only when the server left its block open. `query_stream()` follows the same rule for its own
  block. When its COMMIT is refused before it runs, it now sends ROLLBACK, where 3.3.0 sent nothing and left the block
  failed.

- **A unit begun while a block is open or being begun sends nothing (Huly QB-1283).** It is refused at its entry, or at
  its BEGIN's turn when `begin()` or plain SQL opened a block since. 3.3.0 refused it only while `in_transaction()` read
  true. A unit begun while the BEGIN of another was queued sent its own BEGIN into that block, with its mode and its
  statement timeout, and ran its body there. A `READ ONLY` unit could so make the other's INSERT fail with 25006. The
  text of the refusal is in Changed. Use a SAVEPOINT inside a unit, or another connection.

- **A stream sends nothing once the client has seen the block of its cursor end (Huly QB-1283).** Its next DECLARE or
  FETCH fails with `34000` (see Changed), and its CLOSE is dropped. In 3.3.0 a stream cut by the end of its block sent
  them all the same, and the CLOSE failed inside the block that came next and aborted it. A cursor closed while its
  block lives (`CLOSE ALL`, a `ROLLBACK TO SAVEPOINT` past its DECLARE) gets the server's own 34000. A stream that finds
  a block open when it starts is that block's guest: it sends no BEGIN and never ends the block.

- **A COMMIT that fails in a unit's body is the unit's failure, and nothing the body did after it is committed (Huly
  QB-1283).** Check the reply of a `COMMIT` that the body sends, and stop when it fails (a deferred constraint, 23503).
  In 3.3.0 the unit answered success when the body ignored that reply. The unit now answers the server's error when the
  body returns normally, and rolls back a block that plain SQL left open on the same session. A statement that the body
  sends outside a block commits at once, and a COMMIT the body sent itself stands, whatever the unit answers. When the
  body ended the block itself with a COMMIT, a ROLLBACK or a PREPARE TRANSACTION that the server accepted, the unit
  answers the body's value and sends nothing for that block. 3.3.0 sent a COMMIT of its own after it.

- **A block the body opens by plain SQL after its own is ended by what the unit answers (Huly QB-1283).** This is a body
  that sends `COMMIT; BEGIN; ...`. The unit sends COMMIT when it answers success, as in 3.3.0, and a failure of that
  COMMIT is the unit's. 3.3.0 sent it even when the body's own COMMIT had failed. It sends ROLLBACK when it answers a
  failure: the failed end of its own block, an exception, a `transaction_abort`. To commit and go on inside the unit,
  send `COMMIT AND CHAIN`: the block stays the unit's.

- **A unit whose session ended answers the loss, whatever its body does after it (Huly QB-1283).** When the body returns
  normally, the unit answers `connection is not established; query rejected (the handle is disconnected)`, as in 3.3.0,
  or SQLSTATE 08007 when its COMMIT was in flight. An exception of the body still propagates, and a `transaction_abort`
  gives its own error. The unit ends nothing on a session it did not begin in. A statement that the body sends after the
  loss is refused until the connection is ready again. It then runs on the next session, outside the unit: committed
  alone, or inside whatever block is open there. The first statement on the lost link was answered with the loss, so a
  body that reads its replies stops there.

- **A unit of work no longer ends a stream's transaction (Huly QB-1283).** In 3.3.0 a unit whose body ended its block,
  then began a `query_stream` it did not wait for, committed at its end the block that stream had opened, and the stream
  failed. A block that a stream or another unit opened is its owner's: a unit never ends it.

- **What the streams send for their own block goes out only while the client reads that block as theirs (Huly
  QB-1283).** Another coroutine's string can end the streams' block and leave another one open: `COMMIT AND CHAIN`,
  `SELECT 1; COMMIT; BEGIN`, `SELECT 1; ROLLBACK; BEGIN`. The streams now send nothing after such a string, neither a
  FETCH, nor a CLOSE, nor their COMMIT or ROLLBACK. A stream that still has a DECLARE or a FETCH to send is told `34000`
  (see Changed). The last stream out, its rows all delivered, answers ok where the string committed the block they were
  read in, and `34000` where it undid it: `ROLLBACK AND CHAIN`, or a `COMMIT AND CHAIN` that the server answers
  ROLLBACK. The block the string opened or chained is its sender's to end. In 3.3.0 the streams' statements went into
  that block and undid what it held.

- **Two strings mislead the streams: a later `ROLLBACK AND CHAIN`, and `ROLLBACK TO SAVEPOINT` then `BEGIN` (Huly
  QB-1283).** `ROLLBACK AND CHAIN` is not seen when it comes later in a string (`SELECT 1; ROLLBACK AND CHAIN`): the
  stream's next FETCH fails the chained block, or the streams' COMMIT or ROLLBACK ends it. For a stream in a block it
  found open, `ROLLBACK` then `BEGIN` later in a string is not seen either. `ROLLBACK TO SAVEPOINT` then `BEGIN` in one
  string inside the streams' block reads as its end: the streams send nothing more, and the block is left to the code
  that sent the string. See `readme/queries.md`.

- **An abandoned block is ended where the queue places its end, a unit's as the last stream's: a retry delivers its
  rows, the same coroutine's next write stays (Huly QB-1283).** A deadline or a lost `when_any` may destroy the frame of
  a unit, or of the last stream of the streams' block. In 3.3.0 its block stayed open: a later write ran in it and was
  never committed. The connection now queues the block's ROLLBACK at the destruction: what ran in the block is undone,
  what is queued after it runs outside. A BEGIN not sent yet is never sent: what was queued behind it runs outside any
  transaction, each statement committed alone. A stream begun meanwhile waits for that ROLLBACK, and a unit is refused
  while the block is open. If the server refuses the ROLLBACK, the block stays open and failed until its session ends.
  See `readme/transaction.md`.

- **A connection whose session ended is in no transaction (Huly QB-1283).** `in_transaction()` kept the state of a
  session that had ended with a block open, until the next link was installed, and a `with_transaction` begun then was
  told that it would nest; in 3.3.0 too. The end of a session (the link's loss, `disconnect()`) now ends its transaction
  status before any callback of the application runs. In the error callback of the statement the session ended under,
  `in_transaction()` reads false, and a new unit is told that the connection is not established.

- **The server's error that ended a session is the connection's error, every attempt says how it ended, and a run that
  spends its policy says why its last attempt failed (Huly QB-1283).** When a FATAL of the server ends a session,
  `error()` keeps its message, its SQLSTATE and its fields through the loss of the link, in `on_disconnected` and once
  `down`. Examples are 53300 for a role's connection limit, 57P01 at a shutdown, 57P05 and 25P03 at the idle timeouts.
  An error that failed the replay of a LISTEN is kept too. In 3.3.0 `error()` read `database disconnected`. The query
  the FATAL answered fails with it, and the other statements with `database disconnected`. An ERROR after which the
  session went on ended nothing: a link lost later reads as the loss.

- **A FATAL during the handshake ends the attempt, whatever the hook returns (Huly QB-1283).** This is a FATAL that
  answers a query of the hook, or one read with the start-up's own ReadyForQuery. It is one more attempt, as the policy
  allows, and its error is the FATAL. In 3.3.0 a hook that returned `true` made a ready connection of the session the
  server had ended, and one that returned `false` made a refusal that is not retried. `connect()` now answers `false`.

- **A run that spends its policy names its last attempt's error (Huly QB-1283).** `error()` reads
  `reconnection attempts exhausted -- the last attempt: <that error>`, with ` (SQLSTATE <code>)` when the server sent
  it. 3.3.0 gave the first three words alone. A program that compares the whole text compares its beginning now. The
  words stand alone for `connect_with_retry()` of zero attempts. An armed run of zero attempts reads `reconnection
  attempts exhausted -- the policy allows none; the session ended with: <that error>`. The error is still the client's,
  with no server fields, and `down_reason()` is still `retries_exhausted`.

- **An attempt that ends before the server has answered has an error of its own (Huly QB-1283).** A link closed or reset
  before any answer, or bytes that the protocol refuses before `AuthenticationOk`, reads `database disconnected`, with
  `down_reason()` `peer` or `protocol`. 3.3.0 left a placeholder text. An authentication message that the client cannot
  answer, such as a SCRAM message it cannot read, is named:
  `the client could not answer the server's authentication: <what>`.

- **An authentication method the client does not implement is a refusal, not one more attempt (Huly QB-1283).** This is
  for Kerberos V5, an SCM credential, GSSAPI, SSPI and a SASL offer without SCRAM-SHA-256. The connection is `down` with
  `handshake_refused`, and `error()` reads `the server asks for <it> authentication (code <n>), which this client does
  not implement`. In 3.3.0 a run tried again after such a request. With OpenSSL, 3.3.0 also answered a SASL offer
  without SCRAM as if SCRAM were in it, and tried again unless the server's own error (class 28) ended the run. A build
  without OpenSSL that is asked for SCRAM is refused, as in 3.3.0, and now names the mechanisms the server offered.

- **SCRAM-SHA-256-PLUS on a TLS link that gives no end-point hash is refused by name (Huly QB-1283).** The usual cause
  is a server that presents an Ed25519 certificate. The text begins with `the server offers SCRAM-SHA-256-PLUS, which
  needs the TLS end-point hash, and this link gives none`, after `channel_binding=require: ` where that is set. It is
  refused with SCRAM-SHA-256 offered beside it too. 3.3.0 did not authenticate there either: the server ended the
  exchange with an error of its own (28000, or XX000 `could not find digest for NID UNDEF`). To connect to such a server
  over TLS with SCRAM, set `channel_binding=disable`: the server must offer SCRAM-SHA-256 too. See
  `readme/connection.md`.

- **An authentication request that comes once the start-up is settled ends the link, unanswered (Huly QB-1283).** This
  is a request read under the handshake hook or on a ready session. It is a protocol violation: `down_reason()` is
  `protocol`, and `error()` reads the loss, `database disconnected`. PostgreSQL sends none there.

- **After a `disconnect()`, `error()` reads `database disconnected by client` (Huly QB-1283).** This holds for a ready
  session, a handshake and an attempt whose transport is still being made, once the statements in flight and queued have
  been told. 3.3.0 read `unknown error`, or an earlier failure, before `AuthenticationOk`. It kept a query's error when
  a completion callback made the call. Two situations keep what `error()` holds. A server's error had already ended the
  session. Or there was nothing to end: the connection was `down`, or a run was between two attempts.

- **What a callback submits or throws at a session's end does not replace the connection's error (Huly QB-1283).**
  `error()` is written by the connection's own events: a query's failure, a loss, a `disconnect()`, the end of an
  attempt or of a run. At a session's end, `error()`, `on_disconnected` and `on_down` read that event. In 3.3.0 a
  failure callback that submitted its query again left them reading `connection is not established; query rejected (the
  handle is disconnected)`. On a live session, what a fluent `.then()` threw stays in `error()`, as the failure that
  `await()` reports. What a fluent `.error()` threw is dropped, and the first failure stays, as in 3.3.0.

- **The error an error callback receives is its own copy (Huly QB-1283).** In 3.3.0 the client's own refusal, and a
  fluent `.error()` chained on the connection, handed the connection's `error()` by reference. A `disconnect()` or a new
  statement made in the callback changed its argument, and a `what()` taken before pointed at released storage. A fluent
  `.error()` chained in a block that a session's end fails is now handed the loss, where 3.3.0 handed it
  `unknown error`.

- **A `disconnect()` stays the client's when the peer closes the link under it (Huly QB-1283).** A `disconnect()` made
  outside a callback fails its queries first, then drops the link. If the peer closed the link under one of those
  failure callbacks, 3.3.0 read the end as the peer's: `on_disconnected(peer)`, `down_reason()` `peer`, and a
  reconnection run when a policy was armed. The end is now `user`, no run starts, and what was queued is told
  `database disconnected by client`. A `connect()` begun in such a callback is no longer undone.

- **The hooks that may destroy their connection are stated (Huly QB-1283).** They are `on_retry`, `on_connected`, and
  `on_down` when it ends a `connect()`, a `connect_with_retry()` or a run that did not reach `ready`. They may only when
  no other callback of the connection is on the stack. The hook must then touch nothing it captured. No other hook or
  callback may, as in 3.3.0. From those, defer the destruction with `qb::io::async::defer()`, and do not run the loop
  until every callback of the connection has returned. `readme/connection.md` has the list.

- **A link is no longer installed over the one a callback has just ended (Huly QB-1278).** A callback may call
  `disconnect()`, begin a `connect()` and then run the loop itself. In 3.3.0 the new link was installed inside the
  teardown of the old one, which corrupted the heap. So was an adopted transport, and the link of a callback that
  connects again after a loss. The new attempt now waits until that teardown is over, within the attempt's one deadline
  (see `connect_timeout` under Changed). Past it the attempt has failed: `down` with `down_reason::peer` for a
  `connect()` or an adoption, one more attempt for a run. The transport stays idle meanwhile, and a server may close it
  (`authentication_timeout`). See `readme/connection.md`.

- **`prepare_reconnect()` does nothing under a completion callback, nor while a link is installed or being torn down
  (Huly QB-1278).** The teardown releases the descriptor itself. In 3.3.0 a call made from a query callback after its
  `disconnect()` closed the descriptor and emptied the buffer that the dispatch was still reading, and reset `error()`
  under the callback.

- **No link is installed, and no session started, while a completion callback of the connection runs: a `connect()`
  awaited under one freed that callback's owner under it -- a use-after-free, the same in 3.3.0 (Huly QB-1283).** Such a
  callback is that of a query, a fluent `.then()` or `.error()`, or one told of its session's end. It may spawn a
  `connect()`: the connection comes up once the callback has returned. If it awaits one that needs a new link, it gets
  `false` at `connect_timeout`, and `error()` reads `connection timeout: a completion callback of this connection had
  not returned at the attempt's deadline`, or `connection timeout: the last link's teardown was not over at the
  attempt's deadline`. A `connect()` on a session still ready is answered at once. In the error callback of a query
  refused because the connection is not ready, an awaited `connect()` goes through.

- **The queue does not advance while a completion callback of the connection runs (Huly QB-1283).** A callback that runs
  the loop itself does not see the next statement sent under it, whatever is read meanwhile. What is queued leaves when
  the callback has returned.

- **A `connect()` that fails early does not change how the link before it ended (Huly QB-1283).** This is a `connect()`
  begun in a query callback after its `disconnect()`, whose transport fails before the old link's teardown. In 3.3.0 the
  client's end was then told as the peer's: `on_disconnected(peer)`, and a run started when a policy was armed.

- **A run superseded while it waits between two attempts, and an attempt superseded while its transport is being made,
  answer at once (Huly QB-1283).** After a `disconnect()` made during the back-off, `connect_with_retry()` answers
  `false` at the caller's next loop pass. In 3.3.0 it answered when the back-off was over, up to the policy's
  `max_delay` later. The same holds for a `connect()` whose TCP connection, SSLRequest or TLS handshake is in progress:
  3.3.0 waited for the peer, or for `connect_timeout`. The destruction of the connection ends both waits too. The
  delays, `on_retry` and the order of the hooks are unchanged. On a thread that tracks its suspensions,
  `CoroutineScheduler::dump()` shows a run that waits between two attempts as `pgsql back-off`, where it showed `sleep`.

- **An error callback that throws no longer stops the queue, nor leaves a session half ended (Huly QB-1283).** The
  client refuses a query it cannot send, such as an unknown prepared statement, from `execute()` itself, by calling its
  error callback. When that callback threw in 3.3.0, the session sent nothing more. The queue now goes on, and the
  exception reaches the caller of `execute()` as before. Under a handler of the connection's messages (`on_notify`,
  `on_notice`), the exception leaves at once, and what was queued is sent when the handler has returned. An exception
  that no handler contains there ends the link.

- **A `disconnect()` or a loss completes when an error callback throws (Huly QB-1283).** In 3.3.0 an exception of the
  error callback of the query in flight left the connection half ended. The queued statements were not told, no hook
  ran, and the next `connect()` sent the old queue on the new session. With a policy armed, a loss left the connection
  `reconnecting` for good. Both now complete, contain the exception and log it (see `disconnect()` under Changed).

- **A session's end tells every statement whatever allocation is refused meanwhile (Huly QB-1283).** In 3.3.0 a
  `std::bad_alloc` at a session's end left the statements untold, and the connection's next session sent them. Under a
  completion callback it ended the process. Every statement is now told. An error whose copy is refused keeps its
  `sqlstate` and the server's fields (`server_fields()`), a server's message with them. Its `code`, `severity` and
  `detail` strings may be empty, and with MSVC the text of a client error may read `Unknown exception`: read `sqlstate`.
  In that situation, an `await()` made under one of those callbacks is refused while a statement is still to be told.

- **A transaction begins in the mode it was asked for, or does not begin (Huly QB-1284).** If the memory for the text of
  a `transaction_mode` is refused, the caller of `begin()` or `with_transaction()` gets the refusal, and the statement
  is not sent. In 3.3.0, with MSVC's library, the `BEGIN` was sent without its mode: a block asked SERIALIZABLE, READ
  ONLY ran READ COMMITTED, READ WRITE. With the other libraries the text was cut short, and the server refused it.
  `connection_options::generate_alias()` throws too, where 3.3.0 could leave a text cut short.

- **The PostgreSQL framer ends the link if it cannot keep a message (Huly QB-1284).** When the memory for a message is
  refused, the statement in flight and those behind it hear `database disconnected`. A COMMIT or a PREPARE TRANSACTION
  in flight is told that its outcome is unknown (SQLSTATE 08007). In 3.3.0 the process ended.

- **Block and savepoint cleanup reports allocation failures (Huly QB-1284).** If the client cannot build the command
  that closes a block or a savepoint, it tells the owner before the link ends. The statements that wait on a failed
  block are told at its end. The `ROLLBACK` of an abandoned block has no owner to tell: if its memory is refused, the
  link ends, and the server ends the block with it.

- **A statement reports a failed result copy to its awaiting coroutine (Huly QB-1284).** When memory was refused between
  the answer and the coroutine, 3.3.0 never resumed that coroutine. A copy of the rows, of the count of rows changed or
  of the prepared query that is refused is now the statement's failure, with the text of `std::bad_alloc`. A server's
  error keeps its message, its SQLSTATE and its fields. A BEGIN, a COMMIT, a SAVEPOINT or a NOTIFY needs no such copy,
  so a COMMIT that the server accepted is never told as a failure. A default-constructed `resultset` allocates nothing
  either.

- **An error made at namespace scope has its SQLSTATE (Huly QB-1284).** In 3.3.0 an `error::client_error`, or a
  `db_error` given a code, that a program made at namespace scope could be built before the module's table of codes.
  `sqlstate` then read `unknown_code` with libstdc++, and the process ended with MSVC. The table is a constant now.

- **A reply of success makes no error (Huly QB-1284).** In 3.3.0 each `Reply` made an error of its own, a success too:
  an allocation for every answer on Linux and macOS. The `error()` of a success is now one object that every reply
  shares, with the same text, `unknown error`; a temporary reply gives a copy of it (see Added).

- **A `begin()` or a `savepoint()` that throws leaves nothing of its block (Huly QB-1283).** The command that opens the
  block and the one that ends it are queued as one, before anything is sent. If memory is refused in the call, the call
  throws, the queue is as it was, none of its callbacks is kept, and the session takes the next call. In 3.3.0 it could
  leave a BEGIN with no end, a session that waited for good, or a process that ended. What the callback of an earlier
  statement, refused in that call, queues goes behind the block and not into it. When qb-io's output buffer has to grow
  and cannot, the process ends, as before.

- **A call that throws leaves the session as it was before the call (Huly QB-1283).** This is for a call that fails to
  build or queue its statement, awaited or not, such as one that throws `std::bad_alloc`. It has queued nothing, holds
  nothing of the connection, has evicted no prepared statement, and none of its callbacks is called. In 3.3.0 an
  `execute()` or `prepare()` that threw `std::bad_alloc` stopped the session, a `copy_in()` or `copy_out()` left every
  later one answered `another COPY is active on this connection`, and a `prepare()` on a full cache had evicted another
  statement. A `prepared_cache_capacity()` that throws has evicted nothing. Two other exceptions can leave a call: the
  refusal of a file or a channel, told to the error callback first, and what an error callback throws when the client
  refuses a statement. Look at the exception before you send again. See `readme/queries.md`.

- **The handshake hook is ended by what ends its attempt (Huly QB-1283).** The attempt's deadline, the loss of the link,
  a `disconnect()` and the destruction of the connection now end a hook that waits on something else than its own
  session, such as a timer or another connection. Its coroutine is destroyed where it waits, and `connect()` answers at
  the caller's next loop pass. In 3.3.0 `connect()` was unanswered, and `state()` read `handshaking`, until the hook
  returned. What the hook had begun elsewhere goes on, unless an object that its frame holds stops it when it is
  destroyed: hold such work that way. A hook that waits on a query of its own session is still resumed by that query's
  failure first. A hook that had not begun is not started. See `readme/connection.md`.

- **A cancelled handshake hook may still be alive while the next attempt's hook runs (Huly QB-1283).** It is destroyed
  from the loop, once no coroutine of the thread is executing. Until then, two hooks of one connection can exist at
  once; the session of the first one refuses its queries. Keep a hook's frames on the thread's scheduler: one that
  another scheduler resumes, and that runs the loop from its body, is destroyed under it.

- **An adoption superseded before it began closes the transport it was given (Huly QB-1283).** This is a
  `connect(dsn, raw_io)` whose coroutine had not run yet. In 3.3.0 that transport stayed open until the next adoption or
  the connection's destruction.

- **A new session starts with the connection's result true: the drain's failure belongs to the session that ended (Huly
  QB-1283).** In 3.3.0, after a reconnection or a new `connect()`, every top-level `.then()` of the next session was
  skipped and its `.error()` run, for queries that succeeded, until an `await()`. Each session now starts with the
  result true and `error()` neutral, set when it becomes `ready`, before `on_connected`. A failure of the handshake
  hook's statements does not carry into the session either. Within one live session nothing changes: once a statement
  has failed, every later top-level `.then()` is skipped and its `.error()` runs, until an `await()`.

- **`await()` and `error()`: one rule (Huly QB-1283).** An `await()`, on the connection or through a block, reports in
  its `status` the first failure of its own work: a statement's ERROR, a callback that threw, a session's end, a
  refusal. The failure is recorded when it happens, and nothing that follows replaces it or turns it into a success.
  3.3.0 read the connection's shared `error()` when it returned. It could report the last failure and not the first,
  `unknown error` for a callback that threw, or a success after a loss. A failure found with nothing queued is reported
  too, once. One written earlier in the loop, with work queued since, is told to its own statement only.
  `readme/transaction.md` ("Status and `await`") has the whole rule.

- **What an `await()` leaves in `error()` (Huly QB-1283).** On a live session it resets `error()` and the connection's
  result, as in 3.3.0. If the session ended while it waited, `error()` holds the connection's last word: the loss, the
  FATAL or the client's end, until a new attempt's link is installed. 3.3.0 left `unknown error`. An `await()` made
  while the connection is not `ready`, in a hook or between two attempts, leaves `error()` as it found it. A block's
  `await()` never changes the block's own result: a block that failed is rolled back, awaited or not. A
  `prepare_reconnect()` that takes effect, made with the connection idle or down, its last link gone and no callback of
  it running, clears what the old session left: the next `await()` reads ok.

- **Which COMMIT the client reads in a string (Huly QB-1283).** For the failure above, the client looks at the first
  statement of a string, past blanks, comments and empty statements. A COMMIT that comes later in a string and is
  answered with ROLLBACK is not told as a failure: send COMMIT as a statement of its own, and test its reply. An error
  of any statement of the string still fails it. An inline `query("COMMIT", args...)` commits a good transaction. In a
  failed one, PostgreSQL refuses it with its own 25P02, which does not end the transaction: the block is still open, and
  needs a ROLLBACK. See `readme/transaction.md`.

- **Every statement has one outcome: a statement queued on a failed block is told that it was not sent (Huly QB-1283).**
  3.3.0 dropped it, called neither of its callbacks and never resumed a coroutine that awaited it. Its error callback
  now runs, with a `client_error`, and `stats()` and `on_query_complete` count it. The texts begin with
  `not sent: the block it was queued in had failed -- `, `not sent: the statement it was queued under had failed -- `,
  `not sent: the block it was queued in has ended, rolled back -- ` or
  `not sent: the savepoint it was queued in was rolled back -- `. The cause follows. A callback that queues again on the
  same failed handle is told again.

- **A statement that must run after a failure is queued on the connection (Huly QB-1283).** In the error callback, write
  `db.execute(sql, cb)` on the connection, not on the failed block's handle. It runs after the block's ROLLBACK. Give it
  a callback: `db.execute(sql)` alone returns an awaiter, and queues nothing until it is awaited. A database destroyed
  while a failed block waits for its end runs none of the callbacks queued on it.

- **A callback that throws sends nothing of what it had queued (Huly QB-1283).** This is for the callback of a
  statement, of a `begin()` and of a `savepoint()`, and for what it queued through the handle it was given: each of
  those statements is told that it was not sent. What it queued on the connection itself still runs. 3.3.0 sent the
  first statement that such a callback had queued. When a block awaited from outside its callbacks had failed that way,
  3.3.0 sent its COMMIT. A block whose callback threw is now rolled back, and the `status` of the `await()` carries what
  was thrown. A savepoint whose callback threw is rolled back to, and the enclosing block goes on. Throw an exception
  derived from `std::exception`: no other is caught there.

- **A savepoint reports its own outcome (Huly QB-1283).** When a savepoint is rolled back to, its `await()` says why,
  and a fluent `.error()` chained in it runs, not its `.then()`. The enclosing block goes on and may commit. 3.3.0 ran
  the `.then()`. When the savepoint's error callback throws, the enclosing block is rolled back with that error, and the
  link goes on. 3.3.0 ended the link.

- **An `await()` that could never return is refused (Huly QB-1283).** This is an `await()` made with work queued, under
  a completion callback of its own connection, under a failure callback of its session's end, or under `on_notify` or
  `on_notice`. 3.3.0 hung there. Its `status` is now false at once and names the situation, for example `await() under a
  completion callback of its own connection would never return: ...`. The refusal cancels nothing: the work stays queued
  and runs, or is told its failure if the session has ended. Do not submit it again. An `await()` made in `on_connected`
  is not concerned.

- **An `await()` whose connection or block is destroyed while it waits returns at once (Huly QB-1283).** 3.3.0 read the
  freed connection or block. For a connection that a hook destroys, the status is false, with
  `the connection was destroyed while this await() waited`. For a block awaited from outside its callbacks, it is the
  outcome of the block's statements, with no rows. That `await()` returns when the block's callbacks are done, its
  COMMIT or ROLLBACK still queued. To know the outcome of the COMMIT, await on the connection.

- **A block's reference is valid until the block completes (Huly QB-1283).** This is the `Transaction &` that the
  callback of `begin()` or `savepoint()` is handed. A block that succeeds completes when the statements and callbacks
  queued in it are done, before its COMMIT or its RELEASE is answered. Neither use the reference nor await it after
  that: to know the outcome of the COMMIT, await on the connection. A block or a savepoint that has failed stays valid
  until its ROLLBACK, or its ROLLBACK TO, is answered.

- **`in_transaction()` follows the server's answer to a statement (Huly QB-1283).** For the first statement of a string,
  the status is known when its answer is read; 3.3.0 waited for the ReadyForQuery. START TRANSACTION starts a block as
  BEGIN does. After an ERROR that answers a COMMIT, an END, a ROLLBACK or a PREPARE TRANSACTION, the status stays as it
  was until the ReadyForQuery tells whether the block ended.

- **A class derived from one of the module's `detail` classes keeps its own members (Huly QB-1283).** The virtual
  functions that `detail::Transaction`, `detail::ISqlQuery` and `detail::drained_query_observer` gained since 3.3.0 each
  take a type that 3.3.0 does not have. A member of a program's derived class, whatever its name, is therefore never
  called in the library's place. `detail::Transaction` also has `calling_back()` and `refuses_await()`, answered by the
  `Database`.

- **A database destroyed with queued work runs none of its callbacks, a fluent `.then()` included (Huly QB-1283).** In
  3.3.0 a `.then()` queued on a live session ran its success callback during the destruction of the `Database`. Call
  `disconnect()` first when the callbacks must hear.

- **A `Database` kept in static storage is witnessed through process exit, and what it does there is written down (Huly
  QB-1246).** `exit()` destroys the main thread's event loop before the objects with static storage, so a `static`
  database is destroyed after the loop it ran on. Its destructor asks nothing of that loop, whatever the state of the
  connection. A database destroyed is not disconnected: the queries in flight and queued are discarded with it, and none
  of their callbacks runs, a fluent `.then()` included, which 3.3.0 could run. Call `disconnect()` first, while the loop
  lives, when they must hear. See `readme/connection.md`.

- **A callback of a lost link that connects or disconnects owns the connection from then on (Huly QB-1278).** This is
  for an error callback of the work in flight, as for the `on_disconnected` hook. In 3.3.0 a `connect()` begun in such
  an error callback, with no policy armed, was undone and answered `false`. With a policy armed, a `disconnect()` made
  there was followed by a reconnection run. The loss now decides nothing after them. A loss whose callback connects
  again never settles `down`: `on_down` does not fire for it, although `state()` reads `down` inside that callback.

- **A `disconnect()` made by a callback of a lost link starts no run, whatever policy that callback arms (Huly
  QB-1278).** With no policy armed at the loss, the connection is already `down` when the callback runs, and
  `disconnect()` did nothing in 3.3.0: a policy that the same callback armed then started a run. `disconnect()` on a
  connection that is `down` now keeps it down until the next `connect()`. It also forgets the listened channels, as from
  every other state: the next `connect()` replays no `LISTEN` and counts no reconnection. `down_reason()` stays the one
  of the loss.

- **A handshake frame destroyed while it waits no longer leaves its handle in the connection (Huly QB-1246).** This
  happens when the thread's scheduler is reset or destroyed during a handshake: `reset_coro_scheduler()`, the teardown
  of a `VirtualCore`, the destruction of the listener. In 3.3.0 the destruction of the `Database` then queued the freed
  coroutine, and the loop resumed it.

- **A completion delivered after the thread's loop is destroyed is dropped (Huly QB-1246).** This is for a `Database`
  with static storage, whose destructor runs after the loop. In 3.3.0 its completions reached the destroyed listener.
  While the loop lives, a completion is queued on the thread's current scheduler. This requires qb of the same version.

- **`field_handler.h` compiles when it is the only include (Huly QB-1283).** It did not in 3.3.0.
  `qb::pg::get<T>(field)`, `get(field, value)` and `convert_to(row, tuple)` convert a value as `field.as<T>()` does. On
  NULL, `get<T>(field)` throws `error::field_is_null` for a type that is not optional, and the other two leave a
  variable that is not optional as it was. They empty an optional on NULL, and when the conversion throws. The header's
  second definition of `resultset::row::to()` is gone. The file is still kept out of the install, as since 3.0.

- **`execute_file` and `prepare_file` send a file whole or not at all (Huly QB-1284).** In 3.3.0, when the reading
  failed on the way or its memory was refused, the server ran the part that had been read, or an empty statement, and
  the reply told a success. So did a directory given as the file, on Linux and macOS. Nothing is sent now. A reading
  that fails is `Cannot read SQL file: <path>: <why>`, after `Error reading SQL file: ` in the callback forms. Refused
  memory throws `std::bad_alloc` to the caller in both forms. `SQL file not found` is for a path confirmed missing only.
  Any other path that cannot be opened reports `Cannot open SQL file: <path>`.

- **On Windows the refusal of a SQL file names it whatever alphabet its name is written in (Huly QB-1425).**
  `execute_file()` and `prepare_file()` wrote the name through the code page. For one that page lacks, as in 3.3.0,
  `std::system_error` left the callback forms, no callback called, and the `co_await` of the others, in place of the
  `query_error` they document. The name is now written in UTF-8, half of a surrogate pair as U+FFFD. Elsewhere it is the
  path's own octets, as before.

- **An awaited call that throws as it starts unwinds its coroutine rightly under MSVC (Huly QB-1284).** With `cl` 19.51,
  at `/O1` and `/O2`, memory refused as an awaited statement was queued ended in an access violation. The exception now
  reaches the coroutine that awaits.

- **A unit of work takes its frame from the frame pool under MSVC too (Huly QB-1284).** The coroutine frame of
  `with_transaction` was 4,240 bytes in 3.3.0, past the 4,096 the pool keeps, so each unit paid an allocation of its
  own. With `cl` 19.51 it is 1,920 bytes for a body that answers nothing, and 2,128 for one that answers 32 bytes.

- **A unit of work ends its block before it copies anything of an answer (Huly QB-1284).** In 3.3.0, when memory was
  refused as the error of a `transaction_abort` was copied, the unit sent no ROLLBACK: its block stayed open on the
  connection, and later statements ran inside it. The unit now ends the block first, and then lets the exception out.
  When a COMMIT fails, the unit's or one the body sent, a block still open is ended too before the error is told.

- **A unit of work calls its own functions, whatever the body's namespace declares (Huly QB-1284).** Nothing changes for
  a program of 3.3.0, whose unit already named its own functions in full. Those the unit gained since are named in full
  too: a function template of the same name, declared beside the class of a body, is never called in their place.

- **`connect_with_retry(dsn, policy)` owns its string from the call on (Huly QB-1307).** The task kept a reference
  to the string it was given and read it when it first ran. Made from a temporary and awaited in a later statement --
  `auto run = db.connect_with_retry(make_dsn(), policy);` then `co_await std::move(run);` -- it read a string that had
  ended: undefined behaviour, in 3.3.0 too. The call now copies the string into the task. It is still read when the
  task first runs, and judged as `connect(dsn)` judges it: a string it refuses answers `false`. The copy is made by
  the call: refused its memory, the call throws `std::bad_alloc` and the connection is untouched. No source changes.

- **The pages say where the failure of an `await()` is read (Huly QB-1307).** `await()` returns a `status` by value,
  and on a ready connection it resets the connection's `error()` as it returns: `db.await();` followed by a read of
  `db.error()` misses a failed statement, and `db.await().error()` is a reference into a temporary. The reference and
  the transaction page show the status kept in a variable and read there, and say that an `await()` made under a
  completion callback with work queued is refused at once, cancelling nothing. No code changes.

- **The pages say when a stream's block is rolled back after `on_row` throws (Huly QB-1307).** The reference
  promised the exception after the rollback. That holds for a stream alone in the block `query_stream()` opened. With
  overlapping streams the block is only marked failed, and the exception is rethrown before the `ROLLBACK`, which the
  last stream to leave sends: a statement queued in the `catch` runs inside that block. Wait for every overlapping
  stream before relying on the block having ended. In the caller's own transaction nothing is rolled back, and what
  `on_row` returns is ignored. No code changes.

### Security

- **Each parameter of a connection string is applied, `?ssl_verify=full` among them, or the string is refused (Huly
  QB-1283).** 3.3.0 dropped everything after the `[database]` of a connection string. A `tcp::ssl::database` connected
  from such a string encrypted its link and did not verify the server. 3.4.0 applies each parameter it knows
  (`channel_binding`, `require_auth`, `ssl_verify`) or refuses the string and names it. On 3.3.0, set the field on the
  options, and connect a `tcp::ssl::database` that is idle or down with them: `auto o =
  qb::pg::connection_options::parse(dsn); o.ssl_verify = qb::pg::ssl_verify_mode::full; bool ok = co_await
  db.connect(o);`. Test `ok` before use. Check every connection string that was written to verify the server. 3.3.0 also
  ignored that field on a type that makes no TLS: a `tcp::database` given it connected in cleartext. 3.4.0 refuses it
  before any link, and names the TLS type.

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
