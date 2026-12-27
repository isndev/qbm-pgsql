# Type mapping

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-pgsql @ qb 3.3.0 (C++20 default, C++23
> supported)

How `qbm-pgsql` maps C++ values to PostgreSQL OIDs and wire formats: outbound for bind parameters (`qb::pg::params`) and
inbound for result columns (`field::as<T>()`).

**Prerequisites:** [queries.md](./queries.md) (`prepare`, `params`, `execute`) — **See also:
** [results.md](./results.md) (reading rows), [error_handling.md](./error_handling.md) (`value_is_null`,
`field_type_mismatch`)

**Include:** `#include <qbm/pgsql/pgsql.h>` — the public surface (`params`, `oid`, `type_oid_sequence`, `results`) is in
namespace `qb::pg`. `qbm-pgsql` is a compiled library (static or shared, `qbm::pgsql`); link it with
`target_link_libraries(app PRIVATE qbm::pgsql)`. It is not header-only.

The serialization machinery (`TypeConverter`, `ParamSerializer`, `FieldHandler`) lives under `src/` and is referenced
here so you can navigate the implementation — application code never includes those files.

---

## Concepts

- **OID.** A PostgreSQL type identifier from the `pg_type` catalog (e.g. `23` = `int4`, `1184` = `timestamptz`).
  `qbm-pgsql` models the common ones as `enum class qb::pg::oid` ([`src/qbm/pgsql/pg_types.h`](../src/qbm/pgsql/pg_types.h)).
- **`type_oid_sequence`.** `using type_oid_sequence = std::vector<oid>` ([`src/qbm/pgsql/common.h`](../src/qbm/pgsql/common.h)). You pass
  one to `prepare()` to declare each parameter's type. <!-- src: src/qbm/pgsql/common.h:604-609 -->
- **`params`.** `using params = detail::QueryParams` ([`pgsql.h`](../src/qbm/pgsql/pgsql.h)). A heterogeneous container of bind values
  serialized to PostgreSQL **binary** wire form. <!-- src: pgsql.h:7460 -->
- **`type_mapping<T>`.** Compile-time C++-type → OID lookup ([`src/qbm/pgsql/type_mapping.h`](../src/qbm/pgsql/type_mapping.h)). Drives
  `get_type_oid<T>()` and `fill_types<T...>()`. The primary template is **intentionally ill-formed** (a `static_assert`):
  a C++ type with no mapping is a **hard compile error**, not a silent fallback to OID `705` (unknown). Add a
  `type_mapping<T>` specialization for any new supported type. <!-- src: src/qbm/pgsql/type_mapping.h:69-74 -->
- **`numeric` is mapped too.** Its `type_mapping<numeric>` specialization lives in
  [`src/qbm/pgsql/type_converter.h`](../src/qbm/pgsql/type_converter.h) (where `numeric` is declared), so `get_type_oid<numeric>()` returns
  `1700`, not `705`. <!-- src: src/qbm/pgsql/type_converter.h:1263-1266 -->
- **`TypeConverter<T>`.** The encode/decode engine ([`src/qbm/pgsql/type_converter.h`](../src/qbm/pgsql/type_converter.h)): `to_binary` /
  `to_text` (send) and `from_binary` / `from_text` (receive). Unsupported types fail to compile via `static_assert`.

Two facts shape everything below:

1. **Bind parameters are always sent in binary** — a single format code (1) for every parameter. There is no text
   fallback on the send path, so a value's binary encoding must match what the server expects for its declared OID.
2. **Result columns are decoded per column** by `format_code`. The client requests binary for scalar OIDs and text for
   string-like / catalog OIDs in `Bind`; see [Binary versus text on the wire](#binary-versus-text-on-the-wire).

```mermaid
flowchart LR
    P["params{…} — C++ values"] -- "TypeConverter::to_binary (format 1)" --> SRV["PostgreSQL"]
    SRV --> AS["field.as&lt;T&gt;()"]
    AS -- "binary column" --> FB["TypeConverter::from_binary"]
    AS -- "text column" --> FT["TypeConverter::from_text"]
```

---

## Time and timestamps

PostgreSQL `timestamptz` (OID `1184`) maps to **`qb::wall_time`** — the framework's canonical UTC instant (
`std::chrono::system_clock::time_point`). <!-- src: src/qbm/pgsql/type_mapping.h:155-158 -->

```cpp
// type_mapping.h
template <> struct type_mapping<qb::wall_time> { static constexpr integer type_oid = 1184; }; // timestamptz
```

On the wire a timestamp is an `int64` big-endian count of **microseconds since 2000-01-01 00:00:00 UTC** (the PostgreSQL
epoch). The converter performs an exact integer shift between that epoch and the Unix epoch (`946684800` seconds) with
no floating-point rounding. <!-- src: src/qbm/pgsql/type_converter.h:115-147 -->

Reads of **both** `timestamp` (OID `1114`) and `timestamptz` (OID `1184`) columns decode into `qb::wall_time` — the two
share an identical micros-since-2000 wire layout. <!-- src: src/qbm/pgsql/type_converter.h:841-843 -->

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

// Read a timestamptz column. (src: tests/integration/datatypes/datatypes-roundtrip.cpp:411)
qb::wall_time created = result[0][0].as<qb::wall_time>();
```

> **The retired time tokens are gone.** `qb::Timestamp`, `qb::UtcTimestamp`, `qb::LocalTimestamp`, `qb::Duration`,
`qb::TimePoint`, and helpers like `to_timestamp(...)` / `to_time_point(...)` no longer exist anywhere in `qbm-pgsql`.
> Use `qb::wall_time` for every timestamp. The "micros-since-2000" value is an **internal wire encoding** computed
> inside
`TypeConverter`; it is never a `qb::duration` and is never surfaced to your code.

### Dates past the clock, and the infinities

PostgreSQL's timestamps run from 4714 BC to the year 294276, and `infinity` and `-infinity` are values of the type.
A `qb::wall_time` holds instants only, and how many depends on the C++ library: 1677-09-21 to 2262-04-11 with libstdc++,
which counts nanoseconds; -290308 to 294247 with libc++; about -27258 to 31197 with Microsoft's. A value it does not hold
is never read as another date: the read throws `error::client_error`, whose text names the value and the ways out, for a
column, an element of a `timestamptz[]` and a `std::optional`, in both wire formats.

```cpp
// SELECT expires_at, expires_at::text AS expires_text, expires_at::date AS expires_day FROM licences
qb::wall_time at   = row["expires_at"].as<qb::wall_time>();   // '9999-12-31' throws with libstdc++, 'infinity' everywhere
std::string   text = row["expires_text"].as<std::string>();   // "infinity", "9999-12-31 00:00:00+00", "0044-03-15 00:00:00+00 BC"
qb::date      day  = row["expires_day"].as<qb::date>();       // 9999-12-31 on every platform
```

`qb::date` holds every date PostgreSQL does, 4714 BC to 5874897, on every platform; the two infinities of a `date` are
the same error, and `column::text` is their way out. Written, a date is the one read back, and an instant is read back to
the microsecond, all PostgreSQL holds of a clock of nanoseconds; one the wire format cannot carry is refused before it is
sent, and one past PostgreSQL's own range is refused by the server. To
store "no end", bind the text `infinity` (`$1::text::timestamptz`).
`results.json()` writes every value, the infinities included, and throws for none of them.
<!-- src: src/qbm/pgsql/type_converter.h:118-147; src/qbm/pgsql/type_converter.cpp:369-383,1134-1137 -->

`connect`, `statement`, and `transaction` timeouts are a different concern — they are `qb::duration` (
see [connection.md](./connection.md) and [transaction.md](./transaction.md)), not part of the type-mapping table.

---

## OID ↔ C++ type table

The table below is the **complete set of types that `type_mapping<T>` recognizes** (the send-side auto-deduction
surface) plus how each decodes inbound. Every row has a `type_mapping<T>` specialization, so `get_type_oid<T>()` returns
the listed OID. A C++ type with **no** specialization is a **compile error** when auto-deduced (the primary template
`static_assert`s), not a silent OID `705`; to bind such a value you must declare its OID explicitly — see [Types with no
auto-deduction](#types-without-auto-deduction).

A signed integer is mapped by its width, whatever its name and the platform: two octets are a `smallint`, four an `integer`,
eight a `bigint`. So `short`, `int`, `long` and `long long` all bind, read and fill an array wherever the program is built.
PostgreSQL has no unsigned integer: an unsigned type has no mapping here, and is the compile error above.

| C++ type                                                           | PostgreSQL         |    OID     |   Bind via `params`   |         `as<T>()` decode          |
|:-------------------------------------------------------------------|:-------------------|:----------:|:---------------------:|:---------------------------------:|
| `bool`                                                             | `boolean`          |     16     |          yes          |                yes                |
| `int16_t` / `qb::pg::smallint`                                     | `smallint`         |     21     |          yes          |                yes                |
| `int32_t` / `qb::pg::integer`                                      | `integer`          |     23     |          yes          |                yes                |
| `int64_t` / `qb::pg::bigint`                                       | `bigint`           |     20     |          yes          |                yes                |
| `float`                                                            | `real`             |    700     |          yes          |                yes                |
| `double`                                                           | `double precision` |    701     |          yes          |                yes                |
| `std::string`, `std::string_view`, `const char*`, `char[N]`        | `text`             |     25     |     yes (text=25)     |                yes                |
| `qb::pg::bytea`, `std::vector<char>`, `std::vector<unsigned char>` | `bytea`            |     17     |          yes          |                yes                |
| `qb::wall_time`                                                    | `timestamptz`      |    1184    |          yes          | yes (also reads `timestamp` 1114) |
| `qb::uuid`                                                         | `uuid`             |    2950    |          yes          |                yes                |
| `qb::json`                                                         | `json`             |    114     |          yes          |                yes                |
| `qb::jsonb`                                                        | `jsonb`            |    3802    |          yes          |                yes                |
| `std::optional<T>`                                                 | same OID as `T`    | OID of `T` | yes (NULL when empty) |        yes (NULL → empty)         |

<!-- src: src/qbm/pgsql/type_mapping.h:77-187 -->

`varchar` (1043) and `bpchar` (1042) columns also decode into `std::string` — the bind side always declares string
parameters as `text` (25), which the server coerces. Reading a `text`/`varchar`/`bpchar` column with `as<std::string>()`
works regardless of the declared parameter OID.

### Numeric scalars

Integers and floats round-trip in fixed-width binary. An integer type reads every integer column, `int2`, `int4` and
`int8`: aggregates such as `COUNT(*)` return `int8`. A value outside the range of the type asked for throws
`error::client_error`, it is never cut. `float` and `double` read every number, `numeric` included. The elements of an array
follow the same rule. <!-- src: src/qbm/pgsql/type_converter.h:547-577 -->

`float` / `double` carry `NaN`, `Infinity`, and `-Infinity` correctly in both binary and
text. <!-- src: src/qbm/pgsql/type_converter.h:662-686 -->

The NUMERIC binary decoder retains scale and its existing special-value behavior. It writes the digits in place
(`append_pg_numeric_text`): into the owning `numeric` carrier, or, for a binary `numeric[]` that `results::json()`
exports, straight into the array literal (Huly QB-1087); the public value remains an owned string. Typed array
rendering reads that carrier directly without an intermediate text copy.
<!-- src: src/qbm/pgsql/type_converter.cpp:883-956,1084-1107; src/qbm/pgsql/type_converter.h:1944-1945 -->

### Text and binary blobs

- **Strings.** `std::string`, `std::string_view`, `const char*`, and `char[N]` all map to `text` (25). UTF-8 bytes are
  sent verbatim with a length prefix; no null terminator is transmitted.
- **`bytea`.** `qb::pg::bytea` is a `std::vector<char>` subclass (OID 17). Binary form is the raw bytes; text form is
  PostgreSQL hex (`\x...`). Plain `std::vector<char>` and `std::vector<unsigned char>` map to `bytea` as
  well. <!-- src: src/qbm/pgsql/type_converter.h:442-445, 496-505 -->

### Boolean

`bool` sends a single `0`/`1` byte. On decode, the binary path reads one raw byte; <!-- src: src/qbm/pgsql/type_converter.h:582-589 -->
the text path takes `t`, `true`, `1`, `yes`, `y`, `on` as true, `f`, `false`, `0`, `no`, `n`, `off` as false, and throws `client_error` for any other text. <!-- src: src/qbm/pgsql/type_converter.h:687-693 -->

### JSON and JSONB

- **`qb::json` → `json` (114).** Sent and received as JSON text with a length prefix.
- **`qb::jsonb` → `jsonb` (3802).** Sent in PostgreSQL's `jsonb_recv` binary form (a version byte `1` followed by UTF-8
  JSON). Unlike string-like types, **`jsonb` stays binary on the result wire** — it is not in the text-preferring
  set. <!-- src: src/qbm/pgsql/type_converter.h:1006-1047; src/qbm/pgsql/common.h:504 (jsonb binary case) -->

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

qb::jsonb doc = result[0][0].as<qb::jsonb>(); // jsonb column, binary on the wire
```

`qb::json` is `nlohmann::json`; `qb::jsonb` wraps one such DOM (see [`qb/json.h`](https://github.com/isndev/qb/blob/main/src/qb/json.h)).
The decoders preserve JSON structure: `[[1,2]]` stays an array of arrays. PostgreSQL's binary JSON and JSONB
payloads carry no marker that would turn a pair array into an object.

`qb::jsonb` keeps its existing DOM layout. A typed JSONB read now throws `error::client_error` if a
PostgreSQL number would change **decimal value** when parsed into that DOM; this includes out-of-range integers
whose decimal value changes and decimals rounded by `double`, even inside arrays or objects. Equal
values with different spellings, such as `1.2300` and `1.23`, remain readable. A valid number beyond
the DOM floating range (for example `1e400`) also throws `client_error`; malformed JSON throws an
`error::db_error` that is no `client_error`. <!-- src: src/qbm/pgsql/type_converter.cpp:673-772 -->

Typed decoding validates each floating lexeme while building the DOM in supported
nlohmann configurations. Other versions or configurations retain the checked public
parser with the same value and error contract. A later rejection may follow allocation
of an owning DOM prefix; that prefix is destroyed and never returned. Exact canonical
text access avoids DOM construction. Library and consumer JSON build flags must agree.
<!-- src: src/qbm/pgsql/type_converter.cpp:726-772 -->

For an exact value, read the server's canonical JSONB text directly from the field:

```cpp
auto field = result[0][0];
std::string_view json_text = field.jsonb_text();      // zero-copy; borrows backing row storage
std::string owned_text = field.jsonb_text_copy();     // safe after result is destroyed
```

`jsonb_text()` requires a non-NULL JSONB column. It checks the OID, format and binary version,
removes the binary version byte, and returns a view into the backing row storage. A callback
`results` object is borrowed: copying that object or retaining its `field` does not keep the
rows alive after the callback. Take `jsonb_text_copy()` inside the callback, or call
`deep_snapshot()` and take the view from that owning snapshot. A coroutine reply already owns
its result snapshot. The field API accepts the server's result payload (version byte plus text);
the direct converter's legacy four-byte-prefixed compatibility does not extend to fields.
The text is exact relative to PostgreSQL's canonical `jsonb::text` output, which may already
differ from the input in spaces, key order or
duplicate keys. `jsonb_text_copy()` makes an owning copy. SQL NULL throws `value_is_null`; invalid
OID, format or version throws `client_error`. <!-- src: src/qbm/pgsql/resultset.cpp:194-221,292-298 -->

### UUID

`qb::uuid` ↔ `uuid` (2950). Binary form is the 16 raw bytes; text form is the canonical
`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`. Decode accepts either the bare 16 bytes or a 4-byte-prefixed 20-byte
buffer. <!-- src: src/qbm/pgsql/type_converter.h:757-839 -->

```cpp
qb::uuid id = result[0][0].as<qb::uuid>(); // src: tests/integration/datatypes/datatypes-roundtrip.cpp:362
```

### Arrays

A 1-D `std::vector<T>` **does** round-trip as a PostgreSQL array. On the send side, `param_serializer`'s `add_vector`
serializes the vector in PostgreSQL's binary array wire form and declares the matching array OID; on the receive side,
`field.as<std::vector<T>>()` decodes it via `decode_pg_array` (the `QB_PG_DEFINE_ARRAY_CONVERTER`
specializations), and a column whose array can hold NULL elements is read as `std::vector<std::optional<T>>` — the
same specialisations, for every element type below, on both the result and the parameter side (a `nullopt` element
binds as the NULL element, has-null flag raised). The TEXT format (a column served by the simple query protocol) is
parsed and rendered too: `from_text` reads the `{a,"b c",NULL}` literal with its quoting and escapes, `to_text` writes
it. <!-- src: src/qbm/pgsql/param_serializer.h:596-620; src/qbm/pgsql/type_converter.h:1616-2056 -->

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

// Bind an int4[] and read it back.
auto ex  = co_await db.execute("ins_tags", params{std::vector<int32_t>{1, 2, 3}});
std::vector<int32_t> tags = row[0].as<std::vector<int32_t>>();
```

Supported element types and their array OIDs:

| Element `T`            | PostgreSQL array | Array OID |
|:-----------------------|:-----------------|:---------:|
| `bool`                 | `boolean[]`      |   1000    |
| `int16_t` / `smallint` | `int2[]`         |   1005    |
| `int32_t` / `integer`  | `int4[]`         |   1007    |
| `int64_t` / `bigint`   | `int8[]`         |   1016    |
| `float`                | `float4[]`       |   1021    |
| `double`               | `float8[]`       |   1022    |
| `std::string`          | `text[]`         |   1009    |
| `qb::uuid`             | `uuid[]`         |   2951    |
| `qb::wall_time`        | `timestamptz[]`  |   1185    |
| `qb::pg::detail::numeric` | `numeric[]`   |   1231    |
| `qb::json`             | `json[]`         |    199    |
| `qb::jsonb`            | `jsonb[]`        |   3807    |

An integer element is mapped by its width, as an integer on its own.
All the array types above use binary results for prepared queries; simple queries return
text. For array parameters, `to_text` quotes timestamp and JSON/JSONB elements and escapes embedded
quotes and backslashes. For binary `json[]` and `jsonb[]` results, `results.json()` quotes elements
only where PostgreSQL does. In `std::vector<std::optional<qb::json>>` (or `qb::jsonb`),
a JSON `null` is a present JSON value; only an empty optional is a SQL NULL element.
An empty vector binds an empty array, not a SQL NULL array.
From a `const qb::json`, build the element explicitly — `std::optional<qb::json>(doc)`: with
nlohmann 3.12, MSVC rejects copy-initialising the optional from it, and a brace list such as
`{doc, std::nullopt}` then fails to compile or falls back to `vector(count, value)`, converting
the document to a count.
<!-- src: src/qbm/pgsql/common.h:512-525; src/qbm/pgsql/type_converter.h:1909-2003 -->

Limits:

- **1-D only, loudly.** A multi-dimensional array — `ndim > 1` on the binary wire, a nested `{` in the text literal —
  throws `field_type_mismatch`: a flat `std::vector<T>` cannot hold its shape, and until 3.2 the decoder flattened it
  row-major in silence. Unnest it in SQL (`ARRAY(SELECT unnest(col))`) or read the column as text. The send path
  declares a 1-D array. <!-- src: src/qbm/pgsql/type_converter.h:1641-1644 -->
- **Decoding covers the element types above; binding goes further.** `as<std::vector<T>>()` decodes the listed types. A
  `std::vector<T>` *parameter* binds for any element type with a scalar converter and a PostgreSQL array companion —
  including `qb::date`, `qb::time_of_day`, `qb::time_of_day_tz` and `qb::calendar_interval`
  (`src/qbm/pgsql/pg_types.h:335-380`) — as its
  concrete array type; only an element with no array companion throws `std::invalid_argument` at bind time (no
  `anyarray` fallback). Reading one of those other arrays back has no `as<std::vector<T>>()` decoder yet.
- **`std::vector<char>` / `std::vector<unsigned char>` / `std::vector<std::byte>` stay on the `bytea` path**, not the
  array path (see [Text and binary blobs](#text-and-binary-blobs)).
- **A SQL NULL element throws `value_is_null` into a `std::vector<T>`** — the vector cannot represent SQL `NULL` for an
  element, and until 3.2 it default-constructed the slot (`{1,NULL,3}` read as `{1,0,3}`). Read the column as
  `std::vector<std::optional<T>>` and the element is `std::nullopt`. A malformed value (a truncated header, an element
  running past the buffer, an unterminated literal) throws `client_error`, never an empty or partial vector.
  <!-- src: src/qbm/pgsql/type_converter.h:1663-1670, :1871-1880 -->

To declare an array parameter type explicitly in `prepare`, pass the array OID (the `oid` enum carries `*_array`
members, e.g. `oid::int4_array`).

---

## NULL handling

- **Sending NULL.** Put `std::nullopt` or an empty `std::optional<T>` in `params`. The binary encoder writes the `-1`
  length sentinel for a disengaged optional. <!-- src: src/qbm/pgsql/type_converter.h:451-460 -->
- **Reading NULL.** Use `field.is_null()`, or extract into `std::optional<U>` for a non-throwing decode (`std::nullopt`
  on NULL).
- **Reading NULL into a non-optional `T`** raises `qb::pg::error::value_is_null`.

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

// Send a SQL NULL for $2.
auto r = co_await db.execute("ins", params{42, std::optional<std::string>{}});

// Read a possibly-NULL column without throwing.
std::optional<std::string> label = row[1].as<std::optional<std::string>>();
```

`std::optional<T>` inherits `T`'s OID, so an `std::optional<int32_t>` parameter is still declared as `int4` (23). SQL
NULL is detected by the caller via `field.is_null()` before any converter runs (decode receives the value bytes
only). <!-- src: src/qbm/pgsql/type_mapping.h:184-187; src/qbm/pgsql/type_converter.h:607-615 -->

---

## Declaring parameter types in `prepare`

`prepare()` takes a `type_oid_sequence` whose entries line up positionally with `$1 … $n`:

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

// src: tests/integration/datatypes/datatypes-roundtrip.cpp:355 (brace-init of oid)
auto pr = co_await db.prepare(
    "ins",
    "INSERT INTO t (n, label, at) VALUES ($1, $2, $3)",
    type_oid_sequence{oid::int4, oid::text, oid::timestamptz});
if (!pr) { /* inspect pr.error() */ }

auto ex = co_await db.execute("ins",
    params{42, std::string{"x"}, qb::wall_now()});
```

The parameter count and the declared-type count must each fit in a signed 16-bit field (≤ 32767); `prepare` rejects more
declared types and `params` serialization throws `std::length_error` past 32767 values, because a wrapped `int16` count
would desynchronize the wire stream. <!-- src: src/qbm/pgsql/queries.h:964-976; src/qbm/pgsql/param_serializer.h:102-117 -->

Each individual bind value is also framed as `[int32 byte-length][payload]`, so a **single parameter ≥ 2 GiB** is
rejected — `params` throws a `std::length_error` that names it (`parameter $3 is longer than ...`) rather than let the
signed `int32` length wrap while the true bytes are still appended (which would desynchronize the Bind message). One
guard, `checked_param_length`, covers every variable-length
bind write: scalar strings, `bytea`, arrays, and `json`/`jsonb`. <!-- src: src/qbm/pgsql/pg_types.h:63-70; src/qbm/pgsql/type_converter.h:333-355,1751; src/qbm/pgsql/param_serializer.cpp:50,114,119,124,129 -->

If you omit a type (`type_oid_sequence{}` or fewer entries than parameters), the server infers it. Explicit OIDs are
safer for overloaded operators and for `NULL` parameters whose type the server cannot infer.

---

## Binary versus text on the wire

- **Parameters:** always binary (format code 1, applied uniformly). <!-- src: src/qbm/pgsql/queries.h:1076-1085 -->
- **Result columns:** chosen per column by `type_oid_prefers_binary_result_format(oid)` ([
  `src/qbm/pgsql/common.h`](../src/qbm/pgsql/common.h)). After `Bind`, the client patches each `RowDescription` column's `format_code` to
  match what it requested, via `sync_field_format_codes_with_extended_query_bind` (because `Describe('S')` always
  reports `0`). <!-- src: src/qbm/pgsql/common.h:489-541 -->
    - **Binary on the wire** (format code 1) is an **opt-in whitelist** of OIDs with a `from_binary` decoder:
      `bool`, `int2`, `int4`, `int8`, `float4`, `float8`, `numeric`,
      `bytea`, `uuid`, `jsonb`, `timestamp`, `timestamptz`, `date`, `time`, `timetz`, `interval`, and the 1-D
      array OIDs (`boolean_array`, `int2_array`, `int4_array`, `int8_array`, `float4_array`, `float8_array`,
      `text_array`, `uuid_array`, `timestamptz_array`, `numeric_array`, `json_array`, `jsonb_array`).
      <!-- src: src/qbm/pgsql/common.h:489-525 -->
    - **Text on the wire** (format code 0) is the **default**, reached by the `switch`'s `default:` arm: every OID the
      list above does not name — `text`, `varchar`, `bpchar`, `name`, `unknown`, `xml`, `cstring`, `json`, `tsvector`,
      `tsquery`, `gtsvector`, the `reg*` catalog types, `money` (`cash`), the network / bit / geometric / range types,
      and every extension OID. These decode through the text path so they match `std::string` consumption.
      <!-- src: src/qbm/pgsql/common.h:526-529 -->

  The polarity matters: this is deliberately the inverse of a denylist, so a type the module cannot decode in binary
  degrades to its readable text form instead of letting raw binary bytes reach the `std::string` decoder.

A **simple** query (`execute("SELECT …")` without a prepared statement) commonly returns text columns (format code 0)
regardless of OID; `field::as<T>()` branches on the actual `format_code` and routes to `from_text` or `from_binary`
accordingly, so the same `as<T>()` call works on either path. An `as<std::optional<T>>()` read first checks SQL NULL
metadata, then decodes a present value as `T`; empty text stays present and binary numeric values keep their
column-OID conversion. <!-- src: src/qbm/pgsql/resultset.h:560-588,592,602,612 -->

An OID the whitelist does not name — every extension type, `citext` among them — therefore arrives as **text**, which
`as<std::string>()` reads correctly; there is no "silently classified as binary" direction to guard against. To move a
type onto the binary path, implement its `TypeConverter::from_binary` and add its OID to that `switch`.
<!-- src: src/qbm/pgsql/common.h:481-491 -->

A binary column is read as the types that hold its values, and as no other: `sum(bigint)` is a `numeric`, and read as an
`int64_t` it throws `error::field_type_mismatch`, which names the column and its type. Cast it in the query
(`sum(n)::bigint`) or read it as what it is. 3.3.0 read the octets as they were: 5 came out as 281474976710656.
<!-- src: src/qbm/pgsql/type_converter.h:1504-1544 -->

| `T`                                                       | Binary columns `as<T>()` reads                                       |
|:----------------------------------------------------------|:---------------------------------------------------------------------|
| `short`, `int`, `long`, `long long`                       | `int2`, `int4`, `int8`                                               |
| `float`, `double`                                         | `int2`, `int4`, `int8`, `float4`, `float8`, `numeric`                |
| `qb::wall_time`                                           | `timestamp`, `timestamptz`                                           |
| `qb::calendar_interval`, `std::chrono::duration`          | `interval`                                                           |
| `bool`, `qb::jsonb`, `qb::date`, `qb::time_of_day`, `qb::time_of_day_tz`, `numeric` | the type of that name                      |
| `qb::uuid`                                                | `uuid`, a `bytea` of sixteen octets                                  |
| `qb::json`                                                | a `bytea` that holds its text (a `json` column comes as text)        |
| `std::vector<T>`, `std::vector<std::optional<T>>`         | the arrays whose elements a `T` reads                                |
| `std::string`, `qb::pg::bytea`, the vectors of octets     | every column: its octets as they came                                |

A text column has no such table: its text is parsed as a `T`, and a text that is no `T` throws `error::client_error`. The
whole text is the number, blanks around it aside: a `numeric` `12.75` is no `int`. If you need the text form of a
whitelisted type, cast it in SQL (`SELECT id::text`).

---

## Types without auto-deduction

The temporal and exact-decimal types below **do** have a `type_mapping<T>` specialization, so `get_type_oid<T>()` and
`fill_types<T...>()` return the OID listed here — they auto-deduce correctly and do **not** fall back to `705`. The civil
types' specializations live in [`src/qbm/pgsql/type_mapping.h`](../src/qbm/pgsql/type_mapping.h); `numeric`'s lives in
[`src/qbm/pgsql/type_converter.h`](../src/qbm/pgsql/type_converter.h) (next to its declaration). They are gathered here because they are the
non-scalar mappings most worth knowing. A `std::string` binds as `text`/25; declaring a NUMERIC parameter OID does
not convert its bytes into PostgreSQL's binary NUMERIC layout. Use the exact-decimal marker for that layout:

| C++ type                             | PostgreSQL            | OID  | Notes                                                                                                                                                                                                               |
|:-------------------------------------|:----------------------|:----:|:--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `qb::date`                           | `date`                | 1082 | **Recommended.** Calendar date (civil, no time/zone) from `qb/system/time.h`, built on `std::chrono::sys_days`.                                                                                                     |
| `qb::time_of_day`                    | `time`                | 1083 | **Recommended.** Microseconds since midnight (civil time of day).                                                                                                                                                   |
| `qb::time_of_day_tz`                 | `timetz`              | 1266 | **Recommended.** Time of day plus a fixed UTC offset (east-positive; the converter handles PostgreSQL's west-positive wire sign).                                                                                   |
| `qb::calendar_interval`              | `interval`            | 1186 | **Recommended.** Lossless `{months, days, micros}`; round-trips real intervals carrying days/months. Reads binary and the default `postgres` text.                                                                                                                |
| `qb::pg::detail::numeric`            | `numeric` / `decimal` | 1700 | Wraps an exact decimal **string**; the binary digit-array codec preserves arbitrary precision. Not an arithmetic type (value-equality only).                                                                        |
| `std::chrono::duration<Rep, Period>` | `interval`            | 1186 | Convenience "total span" mapping. **Lossy**: on receive, months/days are folded into the span (per `EXTRACT(EPOCH)`); on send only the microseconds component is written. Use `qb::calendar_interval` for fidelity. |

<!-- src: src/qbm/pgsql/type_mapping.h:161-181; src/qbm/pgsql/type_converter.h:1263-1266 -->

The `qb::*` civil types are public (`qb` namespace, `qb/system/time.h`). For an exact-decimal prepared parameter, bind
`qb::pg::detail::numeric`: its `TypeConverter` writes the binary NUMERIC header and digits, and its `type_mapping`
declares OID 1700. Read a binary NUMERIC result with the same marker's `.str()`:

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

auto pr = co_await db.prepare("read_amt",
    "SELECT $1::numeric AS amount",
    type_oid_sequence{oid::numeric});
if (!pr.ok()) co_return; // handle pr.error() in application code

auto ex = co_await db.execute("read_amt", params{detail::numeric{"1234.5600"}});
if (!ex.ok()) co_return; // handle ex.error() in application code
if (ex.result().size() == 1) {
    std::string amount = ex.result()[0][0].as<detail::numeric>().str(); // "1234.5600"
}
```

For a text parameter instead, prepare it as `oid::text`, cast `$1::numeric` in SQL, and select the result as
`::text` before reading `as<std::string>()`. `std::string` bytes themselves are not binary NUMERIC.

> **Contract reminder.** `from_binary` receives the field **value bytes only** — the per-field 4-byte length prefix is
> stripped by the protocol layer before `TypeConverter` is called. `to_binary` writes the prefixed form
`[int32 length][value]` (the Bind/param framing). Every converter accepts the value-only form and, defensively, also the
> prefixed form, so `to_binary`→`from_binary` round-trips on a hand-built buffer. (A temporal decoder that reads at
`buffer.data()+4` instead of `buffer.data()` mis-decodes the unprefixed wire value — the classic off-by-4; the `date`/
`time`/`timetz`/`interval` converters are regression-tested against PostgreSQL `*_send()` ground truth to prevent it.)

---

## Tuple extraction

`resultset::row::to` fills a `std::tuple` (or a `std::tie` of references), applying the same per-element rules as
`as<T>()`:

```cpp
#include <qbm/pgsql/pgsql.h>
using namespace qb::pg;

std::tuple<int, std::string, bool> data;
row.to(data);

int a;
std::optional<std::string> b;   // NULL-safe element
bool c;
row.to(std::tie(a, b, c));
```

`row_to_impl` expands into one `as<T>()` per column, matched to the tuple element at the same index — so each element
is converted per its own declared type. <!-- src: src/qbm/pgsql/resultset.h:852-856,864-868,966-980 -->

---

## Pitfalls

- **Do not reach for retired timestamp types.** `qb::Timestamp` / `qb::UtcTimestamp` / `qb::LocalTimestamp` and
  `to_timestamp(...)` no longer exist. Every timestamp is `qb::wall_time`.
- **A C++ type with no `type_mapping<T>` entry is a compile error when auto-deduced** — the primary template
  `static_assert`s; it no longer silently binds OID `705` ('unknown'). `numeric` and the `qb::*` civil types **do** have
  mappings and auto-deduce to their real OIDs. The one case that still needs an explicit OID is binding a `numeric`
  column from a `std::string` (which deduces to `text`/25) — pass `oid::numeric` in `prepare`'s `type_oid_sequence`.
- **`std::chrono::duration` → `interval` is lossy** (months/days collapse into a total span). Use
  `qb::calendar_interval` to round-trip an interval's months/days/micros exactly.
- **Arrays do round-trip.** A `std::vector<T>` parameter is sent as the matching PG array and
  `field.as<std::vector<T>>()` decodes one (1-D, the element types of the table above). A NULL element throws
  `error::value_is_null`, unless the vector is one of `std::optional<T>`.
- **`numeric` is value-equality-only (`operator==`).** It is not arithmetic — there is no `operator+`. Do arithmetic in
  your domain layer or in SQL.
- **An integer is read by its value, not by its width.** Any integer type reads `int2`, `int4` and `int8` columns, and
  throws for a value it cannot hold. A `numeric`, the result of `sum(bigint)`, is no integer column: cast it in the query.
- **A text that is not the type's is an error, not a default.** `query()` returns text, a prepared statement binary, and
  the two read the same: a text no `date`, `time`, `timetz`, `timestamp`, `bool`, `uuid` or `bytea` of the server's reads
  as (a `DateStyle` other than ISO writes some) throws `error::client_error`. An `interval` reads in the default `postgres`
  style. For other styles use `SET IntervalStyle = postgres`, a prepared statement or `std::string`.

---

## See also

- [queries.md](./queries.md) — `prepare`, `params`, `execute`
- [results.md](./results.md) — iterating rows, `as<T>()`
- [error_handling.md](./error_handling.md) — `value_is_null`, `field_type_mismatch`
- [connection.md](./connection.md) — connection and `qb::duration` timeouts

### Implementation map (contributors)

| Concern                           | File                                                                                                       |
|:----------------------------------|:-----------------------------------------------------------------------------------------------------------|
| OID enum + C++ aliases            | [`src/qbm/pgsql/pg_types.h`](../src/qbm/pgsql/pg_types.h)                                                                      |
| C++ → OID (`type_mapping<T>`)     | [`src/qbm/pgsql/type_mapping.h`](../src/qbm/pgsql/type_mapping.h)                                                              |
| Encode / decode (`TypeConverter`) | [`src/qbm/pgsql/type_converter.h`](../src/qbm/pgsql/type_converter.h)                                                          |
| `params` → `Bind` buffer          | [`src/qbm/pgsql/param_serializer.h`](../src/qbm/pgsql/param_serializer.h)                                                      |
| Column decode (`as<T>`)           | [`src/qbm/pgsql/resultset.h`](../src/qbm/pgsql/resultset.h), [`src/qbm/pgsql/param_unserializer.h`](../src/qbm/pgsql/param_unserializer.h)         |
| Result-format selection           | [`src/qbm/pgsql/common.h`](../src/qbm/pgsql/common.h) (`type_oid_prefers_binary_result_format`)                                |
