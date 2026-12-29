# Result sets and field access

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

How to read rows and columns from `qb::pg::results` — the container a query hands back — using container iteration,
indexed access, and typed `field.as<T>()` conversions, with NULL handled through `std::optional<T>`.

**Prerequisites:** [queries.md](./queries.md) (how a query produces a result), [README.md](./README.md) (module setup) —
**See also:** [types.md](./types.md) (the `TypeConverter<T>` set that backs
`as<T>()`), [error_handling.md](./error_handling.md) (`value_is_null`, type
mismatches), [transaction.md](./transaction.md) (the `status` / `await()` path).

---

## Summary

A query returns a `qb::pg::results` object. `results` is a public alias (`pgsql.h:7567-7573`) for the result-set class, which
is defined as `qb::pg::resultset` (`resultset.h:104`). The form `detail::resultset` resolves to the same type via a
`using namespace qb::pg;` directive (`pgsql.h:454`). Either spelling (`qb::pg::results`, `qb::pg::resultset`) is valid;
`results` is the recommended public name. You reach a result set through three paths:

- **Callback** — the success callback's second parameter, `(qb::pg::transaction&, qb::pg::results)`.
- **Coroutine** — `co_await tr.execute(...)` yields a `Reply<resultset>`; on success `reply.result()` is the result set.
- **Blocking** — `Transaction::await()` returns a `status`; on success `status.results()` is the result set.

`results` is a row-wise container. Each `results::row` is a container of `results::field` cells. Both `row` and `field`
are non-owning views into the parent `results` — they hold a pointer plus indices and own no buffer, so they must not
outlive the `results` object that vended them (`resultset.h:319-321`).

You include nothing extra: `#include <qbm/pgsql/pgsql.h>` pulls `resultset.h` through the transaction stack.

---

## Concepts

### Ownership: owning vs borrowing result sets

`results` is internally a `std::shared_ptr<const result_impl>` (`resultset.h:762`), so copying one is cheap and copies
are safe. There are two flavors:

- An **owning** result set holds a real allocation and keeps its rows alive. `deep_snapshot()` and the coroutine path
  produce owning result sets. A snapshot of an answer with no column, no row and no count, like a default-constructed
  result set, has nothing to own: it reads as an empty one, for as long as you keep it, and allocates nothing.
- A **borrowing** result set points at a caller-owned `result_impl` (`resultset.cpp:288-289`). It observes the live row
  buffer but neither frees nor extends it. The result set handed to a synchronous success callback is borrowing.

This matters when you hand rows off past the synchronous callback's return: call `deep_snapshot()` to take an owning
copy first (`resultset.h:161`).

<!-- src: qbm/pgsql/src/qbm/pgsql/resultset.h:161 -->
```cpp
qb::pg::results owned = borrowed.deep_snapshot();   // safe to keep after the callback returns
```

The coroutine path does this for you: a successful `co_await` delivers `rs.deep_snapshot()`, so the `Reply<resultset>`
owns a deep copy and stays valid after the transaction's transient buffers are reused
(`src/qbm/pgsql/commands.h:1168-1174`).

### `operator bool` reflects rows, not DML success

`results::operator bool` and `operator!` report only whether the set is non-empty (`resultset.h:268,284`). A `SELECT 1`
is truthy; an `INSERT`/`UPDATE`/`DELETE` without `RETURNING` is falsy even when it changed rows. To detect a DML effect,
use `rows_affected()` (`resultset.h:298`). It returns the count of the last `CommandComplete` tag that has one,
such as `5` for `INSERT 0 5`: after `BEGIN; UPDATE ...; COMMIT` sent as one text, that of the `UPDATE`.

### Binary vs text decoding is per column

Each column carries a `field_description::format_code` (`Text` or `Binary`). `field::as<T>()` branches on it: binary
fields go through `TypeConverter<T>::from_binary`, text fields through `from_text` (`resultset.h:584-585,595,605`). After an
extended-query execute, the client rewrites the row description's format codes to match what `Bind` requested, so
columns from a prepared/parameterized query are often binary while the same columns from a simple query stay text. You
do not choose the format — `as<T>()` reads it and dispatches correctly.

---

## Reading a result set

### From a coroutine

`co_await` returns a `Reply<resultset>`. Check `reply.ok()` (or `if (reply)`), then take the rows with `reply.result()`.
A named reply lends its rows. A temporary returns the value itself. It moves the value if it can and copies it
from a const temporary (`pg_reply.h:81,86,96,101`). Name a const reply to borrow a move-only value.

<!-- src: qbm/pgsql/tests/integration/api/coro-api.cpp:108-109, :148-149 (co_await query: ok(), then result()) -->
```cpp
#include <qbm/pgsql/pgsql.h>

auto reply = co_await db->query("SELECT id, name FROM users LIMIT 3");
if (!reply.ok())
    co_return;

qb::pg::results rows = std::move(reply).result();
for (qb::pg::results::row const &row : rows) {
    auto id   = row["id"].as<qb::pg::integer>();
    auto name = row["name"].as<std::string>();
    // ...
}
```

### From a callback

The success callback receives the result set by value as its second argument. The error callback takes
`error::db_error const&`.

<!-- src: qbm/pgsql/tests/integration/transaction/transaction-basic.cpp:61-67 -->
```cpp
#include <qbm/pgsql/pgsql.h>

db.execute(
    "SELECT id, name FROM users",
    [](qb::pg::transaction &tr, qb::pg::results result) {
        for (auto const &row : result) {
            auto id = row["id"].as<qb::pg::integer>();
            (void) row["name"].as<std::string>();
        }
    },
    [](qb::pg::error::db_error const &e) { /* handle */ });
```

The `result` here is borrowing. If you need the rows after this lambda returns, snapshot first:
`qb::pg::results kept = result.deep_snapshot();`.

### From `await()` (blocking)

For a blocking drain, pass the discard sentinels and call `await()`. The returned `status` is convertible to `bool`;
`status.results()` returns the result set for that drain (`transaction.h:1359`).

<!-- src: qbm/pgsql/src/qbm/pgsql/transaction.h:1358-1361,1379 -->
```cpp
#include <qbm/pgsql/pgsql.h>

auto st = db.execute("SELECT 1 AS x", qb::pg::discard_query, qb::pg::discard_error).await();
if (st) {
    qb::pg::results r = st.results();
    int x = r[0]["x"].as<int>();
}
```

`status::operator bool` is truthy only when the batch drained with no failed sub-result and
`_error.sqlstate == sqlstate::unknown_code` (the success sentinel) — always test it before calling `results()` (
`transaction.h:1348-1351`).

---

## The `results` container

`results` (alias of `resultset`) is a row-wise container, modeled on a standard C++ container. Only `results` owns
storage; `row` and `field` are non-owning views into it and must not outlive it:

```mermaid
flowchart TD
    RS["qb::pg::results (= qb::pg::resultset)<br/>shared_ptr&lt;const result_impl&gt; — owns the rows"]
    RS --> R0["results::row<br/>non-owning view (parent ptr + row index)"]
    R0 --> F0["results::field<br/>non-owning view of one cell"]
    F0 --> AS["field.as&lt;T&gt;() → Text or Binary path per column format_code"]
    F0 --> TXT["field.text() / view() — zero-copy, valid only while results is alive"]
```

| Capability       | Members                                                                                                  | Notes                                                    |
|:-----------------|:---------------------------------------------------------------------------------------------------------|:---------------------------------------------------------|
| **Size**         | `size()`, `empty()`                                                                                      | Row count; `empty()` is `size() == 0`.                   |
| **Iteration**    | `begin()`/`end()`, `rbegin()`/`rend()`                                                                   | Bidirectional, not random-access (see pitfalls).         |
| **First / last** | `front()`, `back()`                                                                                      | Assert (not throw) on an empty set — guard first.        |
| **Indexed row**  | `operator[](size_type)`, `at(size_type)`                                                                 | `operator[]` asserts; `at()` throws `std::out_of_range`. |
| **DML count**    | `rows_affected()`                                                                                        | `int64_t` from the `CommandComplete` tag.                |
| **Columns**      | `columns_size()`, `field(i)`, `field(name)`, `field_name(i)`, `row_description()`, `index_of_name(name)` | Column metadata.                                         |
| **Truthiness**   | `operator bool`, `operator!`                                                                             | Non-empty test only (not DML success).                   |
| **JSON**         | `json()` → `qb::json`                                                                                    | Array of objects; NULL → JSON null.                      |
| **Snapshot**     | `deep_snapshot()`                                                                                        | Owning deep copy for async hand-off.                     |

```cpp
if (rows.empty())
    return;

for (qb::pg::results::row const &row : rows) {
    process(row);
}
// or by index:
qb::pg::results::row first = rows.at(0);          // checked
```

`index_of_name(name)` returns the column index, or `results::npos` if the name is absent (`resultset.cpp:371-380`) —
useful for a presence check that does not throw. `field(name)` (metadata-by-name) instead throws `std::runtime_error`
when the name is missing (`resultset.cpp:388-397`).

---

## The `row` view

A `results::row` is a non-owning, index-based container of fields.

- `row[i]` throws `std::out_of_range` if `i < 0` or `i >= row.size()` (`resultset.cpp:79-81`).
- `row["name"]` — field by case-sensitive column name. If the name is unknown, `index_of_name` returns `npos` and the
  subsequent indexed access throws `std::out_of_range`.
- `row.size()`, `row.empty()`, `row.begin()`/`row.end()` — field container interface.
- `row.row_index()` — this row's 0-based index in the result set, including rows past 32767 (`resultset.h:346-349`).
- `row_a - row_b` — the signed distance between two rows' ordinals, a `resultset::difference_type`: `std::ptrdiff_t`,
  the row iterator's own, which holds the difference of any two 32-bit ordinals (it was 32-bit before Huly QB-986,
  wrapping past `INT32_MAX`).
- `row.index_of_name(name)` — shortcut to the parent's `index_of_name`.

### Whole-row extraction with `to(...)`

`row::to(...)` fills several typed targets at once. There are positional and named forms (`resultset.h:391-406`):

<!-- src: qbm/pgsql/src/qbm/pgsql/resultset.h:391 -->
```cpp
// positional: columns 0,1,2 in order
int         id;
std::string name;
bool        active;
row.to(id, name, active);

// or into a tuple
std::tuple<int, std::string, bool> t;
row.to(t);

// named: pick columns by name (order-independent)
row.to({"id", "name", "active"}, id, name, active);
```

The named form requires at least as many names as targets, or it throws `error::db_error` with message
`"Not enough names in row data extraction"` before changing any target (`resultset.h:895-905`). Each target decodes through the same path as
`field::as<T>()`, so a NULL into a non-`std::optional` target throws `value_is_null` (see below).

### Typed tuples & structured bindings

For a value-returning, structured-binding-friendly form, decode a row (or a whole result) as a `std::tuple`:

```cpp
// One row -> a typed tuple (structured binding on the std::tuple).
auto [id, name] = row.as<std::tuple<int, std::string>>();

// First row of a result, or std::nullopt if empty.
if (auto r = res.one<int, std::string>())
    auto [id, name] = *r;

// Every row, eager, ready for structured-binding iteration.
for (auto [id, name] : res.all<int, std::string>())
    std::cout << id << ' ' << name << '\n';

// Lazy view (no intermediate vector) — borrows the result set.
for (auto [id, name] : res.rows<int, std::string>())
    std::cout << id << ' ' << name << '\n';
```

`row::as<Tuple>()` requires a `std::tuple<...>` (a `static_assert` rejects scalars — use `row[i].as<T>()` for a single
column). Each element decodes through `field::as<T>()`; use `std::optional<T>` in the tuple to read a nullable column.
`res.one<Ts...>()` returns `std::optional<std::tuple<Ts...>>`; `res.all<Ts...>()` returns
`std::vector<std::tuple<Ts...>>`; `res.rows<Ts...>()` returns a lazy `std::ranges` view of `std::tuple<Ts...>` (valid
only while the result set is alive).

---

## The `field` view

A `results::field` is a non-owning view of one cell. Its core members:

| Member                         | Returns / behavior                                                                                                                                                                    |
|:-------------------------------|:--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `as<T>()`                      | Decode the cell to `T`; throws `error::value_is_null` if NULL and `T` is not nullable.                                                                                                |
| `to(T &val)`                   | Out-parameter form; for nullable `T` writes a null sentinel, otherwise throws on NULL.                                                                                                |
| `to(std::optional<T> &val)`    | NULL-safe out-parameter; empty optional on NULL.                                                                                                                                      |
| `text()`                       | **Zero-copy** `std::string_view` of the field bytes (no allocation). Valid only while the result set is alive. Prefer over `as<std::string>()` to read a text column without copying. |
| `view()`                       | **Zero-copy** `std::span<const std::byte>` of the raw field bytes on the wire (text or binary per the column's format). Valid only while the result set is alive.                     |
| `is_null()`                    | `true` if the cell is SQL NULL.                                                                                                                                                       |
| `empty()`                      | `true` if the cell is empty (and not null).                                                                                                                                           |
| `name()`                       | Column name (`std::string const&`).                                                                                                                                                   |
| `description()`                | `field_description const&` (type OID, format code, etc.).                                                                                                                             |
| `row_index()`, `field_index()` | Position of this cell.                                                                                                                                                                |

### Typed conversion: `as<T>()`

`as<T>()` is the primary accessor. It reads the field's `format_code`, picks the binary or text path, and returns
`std::decay_t<T>` (`resultset.h:546-560`):

<!-- src: qbm/pgsql/tests/integration/datatypes/datatypes-roundtrip.cpp:290-295 -->
```cpp
qb::pg::smallint s   = result[0][0].as<qb::pg::smallint>();
qb::pg::integer  i   = result[0][0].as<qb::pg::integer>();
qb::pg::bigint   b   = result[0][0].as<qb::pg::bigint>();
double           d   = result[0][0].as<double>();
std::string      str = result[0][0].as<std::string>();
std::vector<qb::pg::byte> raw = result[0][0].as<std::vector<qb::pg::byte>>();
```

The supported `T` set is defined by the `TypeConverter<T>` specializations — see [types.md](./types.md). PostgreSQL
`timestamptz` (OID 1184) maps to `qb::wall_time` (integer-microsecond round-trip); use `as<qb::wall_time>()`. The
retired tokens `qb::Timestamp`, `qb::UtcTimestamp`, `to_timestamp(...)`, and similar are no longer part of the API — do
not use them.

### NULL handling

A direct `as<T>()` (or `to(T&)`) on a NULL cell, where `T` is not nullable, throws `error::value_is_null(name())` (
`resultset.h:559`, `resultset.h:518`). To read a possibly-NULL cell without exceptions, extract into `std::optional<U>`:

<!-- src: qbm/pgsql/src/qbm/pgsql/resultset.h:546 -->
```cpp
// as<optional> — empty when NULL
std::optional<std::string> maybe = field.as<std::optional<std::string>>();
if (maybe)
    use(*maybe);

// or the out-parameter form
std::optional<int> v;
field.to(v);                 // v is empty if the cell is NULL

// or test explicitly first
if (!field.is_null())
    use(field.as<int>());
```

`results::json()` checks SQL NULL directly, so a present empty TEXT value remains `""` while SQL NULL becomes JSON null
(`resultset.cpp:709-724`).
`field.as<std::optional<T>>()` uses the same NULL metadata; a present value is decoded through `T`, preserving
empty text and the column-OID conversion for binary numerics (`resultset.h:553-581,590-595`).

### Type mismatches

A binary column whose type a `T` is not read from throws `error::field_type_mismatch`, whose text names the column and its
type: a `numeric` read as an `int64_t`, a `timestamptz` read as an `int64_t`, a `uuid` read as a `std::chrono::duration`. Which
columns each type reads is in [types.md](./types.md#binary-versus-text-on-the-wire). `field.to(value)` throws
`error::db_error` for a `T` that has no binary parser. See [error_handling.md](./error_handling.md).
<!-- src: src/qbm/pgsql/resultset.h:588-591 -->

---

## JSON export

`results::json()` converts the whole set to a `qb::json` array of objects (one object per row, keyed by column name).
Every present value is a JSON string, including numbers, booleans, JSONB, and arrays; SQL NULL is JSON null:

<!-- src: qbm/pgsql/src/qbm/pgsql/resultset.cpp:709-724 -->
```cpp
qb::json j = rows.json();   // e.g. [{"id":"1","name":"ada"}, ...]
```

Text-format columns keep PostgreSQL's text bytes. Binary scalars use their OID's type converter: BYTEA becomes `\x`
hex. Binary JSONB checks the version byte and copies PostgreSQL's canonical JSON text exactly, including pair arrays,
whitespace, and long decimals. Supported binary arrays retain their shape up to six dimensions, including NULL elements.
If any lower bound differs from 1, the literal includes every dimension's bounds (`[1:2][0:1]={{1,NULL},{3,4}}`).
Binary `text[]` and `varchar[]` elements are quoted only for empty strings, case-insensitive `NULL`, whitespace or array syntax.
Unsupported binary OIDs, malformed JSONB versions and overflowing
array bounds throw instead of exporting a changed value. `field.as<std::string>()` still exposes raw binary bytes when
requested directly.
This projection also covers binary UUID, timestamptz, NUMERIC, JSON and JSONB arrays. It reads JSON and JSONB
element text directly from the wire, checking and removing each JSONB version byte. It applies the same quoting
and escaping rules as for `text[]`. In `{1,true,[1],"null",NULL}`, the first three elements are bare.
The quotes around JSON `null` distinguish it from SQL NULL. Decimal precision, whitespace and nested JSON shape
remain intact. This text export does not use the typed JSONB DOM conversion or its numeric-loss rejection.
Internally, element views borrow the field storage only during rendering, and the literal is written in one pass
into one string: the bounds first, then each element's text appended in place, with no typed vector and no string
per element (Huly QB-1087). The returned JSON owns its strings,
so those temporary views impose no lifetime requirement on the exported value and add no public array view type. Each completed row object is moved into the output array,
avoiding a deep copy of its keys and strings. Repeated exports leave the source result unchanged.
<!-- src: src/qbm/pgsql/resultset.cpp:485-610,709-724 -->
Binary `timestamptz` values, including elements of `timestamptz[]`, render in UTC with a `+00` suffix,
independently of the session `TimeZone`. Text-format results retain the server's session-formatted representation;
the exact-text guarantee above applies to JSON/JSONB element content and to preserved array bounds.
A date is written from its own value, not through `qb::wall_time`, and every one PostgreSQL holds has the text a text-format
column gives it in a session in UTC: its year with as many digits as it has (`9999-12-31`, `10000-01-01`), ` BC` at the end
before the year 1 (`0044-03-15 BC`), `infinity` and `-infinity`. Times and timestamps omit trailing fractional zeros
(`00:00:00.5`), including array elements. <!-- src: src/qbm/pgsql/type_converter.cpp:150-168,357-369,409-411,1172-1180,1235-1237 -->
This export is convenient for diagnostics and admin endpoints; use typed `as<T>()` in hot paths.

---

## Pitfalls

- **Views must not outlive the result set.** `row` and `field` are pointers-plus-indices into the parent `results`
  (`resultset.h:319-321`). Storing a `row` or `field` past the lifetime of the `results` that vended it is a
  use-after-free. Copy the data out, or snapshot the whole set with `deep_snapshot()` (`resultset.h:161`).
- **The callback result set is borrowing.** It does not extend the lifetime of the live row buffer. To retain rows after
  a synchronous success callback returns, call `deep_snapshot()` first (`resultset.cpp:291-297`).
- **`operator[]`, `front()`, `back()` assert; they do not throw.** `results::operator[]` only asserts on an out-of-range
  index (UB in a release build past the end); `front()`/`back()` assert on an empty set. Use `at()` for a checked row,
  and guard `front()`/`back()` with `empty()` or `operator bool` (`resultset.cpp:331-350`).
- **`operator bool` is a row-presence test, not DML success.** A successful DML statement with no returned rows is
  falsy. Use `rows_affected()` to detect an effect (`resultset.h:268,298`).
- **Iterators are bidirectional, not random-access.** Comparing iterators from different result sets — or, for field
  iterators, different rows — trips an assert (`resultset.cpp:103,229-230`).
- **Do not share a result set across cores/threads.** Text-format `as<T>()` uses a function-local
  `static ParamUnserializer`; this is safe only because an actor/connection runs on a single `VirtualCore` (one thread).
  Sharing a `results` across cores is a data race (`resultset.h:603`).
- **NULL into a non-`std::optional` target throws.** Always decode possibly-NULL columns as `std::optional<U>`, or guard
  with `is_null()` (`resultset.h:553-561`, `:482`).
- **Retired time tokens are gone.** `timestamptz` maps to `qb::wall_time`; `qb::Timestamp` / `qb::UtcTimestamp` /
  `to_timestamp(...)` no longer exist in this API.
- **A multi-statement simple query yields ONE result.** `execute("SELECT …; SELECT …", …)` collects every statement's
  rows into a single `results` under the last statement's columns: statements of the same shape (column count, types,
  formats) merge, and a statement of a different shape that follows rows already collected fails the whole query with
  a `client_error` — those rows would otherwise decode against the wrong columns (an earlier statement that returned
  no rows is simply superseded). One result set per statement means one `execute` per statement.

---

## See also

- [types.md](./types.md) — the `TypeConverter<T>` set behind `as<T>()`, parameter binding, `qb::wall_time` mapping,
  tuple decode.
- [error_handling.md](./error_handling.md) — `value_is_null`, `field_type_mismatch`, the `db_error` hierarchy.
- [queries.md](./queries.md) — `execute` / prepared paths that produce a result set.
- [transaction.md](./transaction.md) — the callback, coroutine, and `await()` / `status` execution models.
