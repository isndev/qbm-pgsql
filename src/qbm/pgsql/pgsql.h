/**
 * @file pgsql.h
 * @brief PostgreSQL client for the QB Actor Framework
 *
 * This file implements an asynchronous PostgreSQL client integrated with the QB Actor
 * Framework. It provides a non-blocking interface for database operations such as:
 *
 * - Connection management to PostgreSQL databases
 * - Transaction management (begin, commit, rollback)
 * - Support for savepoints within transactions
 * - Simple and prepared statement execution with parameter binding
 * - Efficient query result retrieval and processing
 * - Support for multiple authentication methods (MD5, SCRAM-SHA-256, etc.)
 *
 * The implementation is designed to work with the actor model, allowing
 * database operations to be performed without blocking actor threads. The client
 * fully implements the PostgreSQL wire protocol for efficient communication.
 *
 * Connection / query API (single-threaded qb-io: one event loop + coroutine scheduler
 * per thread; never block the loop inside a callback or coroutine except via
 * explicit suspension).
 *
 * Two orthogonal styles — same method names, different completion model:
 *
 * - **Coroutine completion:** overloads **without** user callbacks return
 *   `pg_reply_awaiter<T>`. Use **only** inside a coroutine: `auto r = co_await db.query("…");`
 *   or `co_await db.execute("…")`, `co_await db.prepare(…)`, `co_await db.begin()`, etc.
 *   From synchronous code, drive the coroutine with `qb::io::async::run_sync` (see
 *   `qb/io/async/coroutine/utils.h`) or spawn a `task` on `coro_scheduler()`. **Do not** call a
 *   blocking wait on the awaiter itself — there is no
 *   `.await()` on `pg_reply_awaiter`.
 *
 * - **Callback + synchronous drain:** pass success/error callbacks; overloads return
 *   `Transaction&` for fluent chaining. To run queued work to completion on the current
 *   thread, call **`Transaction::await()`** (or `qb::pg::await(db)`). For SQL/prepared
 *   ops when you have no real handler, use the constexpr discards:
 *   `execute(sql, discard_query, discard_error)`,
 *   `prepare(name, sql, types, discard_prepare, discard_error)`,
 *   `execute(name, params, discard_query, discard_error)`.
 *
 * - **Connection:** `co_await db.connect()` or `run_sync(db.connect())` — see
 *   `qb/io/async/coroutine/utils.h`.
 *
 * - **Coroutine transaction scope:** `co_await with_transaction(db, [](Transaction &tr) -> task<int>
 * { ... })` runs `BEGIN`, awaits your `task` body (use `tr` / `db` for `co_await tr.execute` /
 * `query`), then `COMMIT` on success or `ROLLBACK` on `transaction_abort`, `commit` failure, or a
 * C++ exception. Overload `with_transaction(db, transaction_mode{...}, f)` sets isolation /
 * read-only / deferrable. When `!reply.ok()` after an operation, throw
 * `transaction_abort{reply.error()}` so the helper rolls back and returns `Reply::failure` instead
 * of calling `COMMIT` on an aborted transaction.
 *
 * **Large-project conventions**
 *
 * - **One style per call stack:** In a `begin` success callback, use only callback overloads
 *   (`execute(..., cb, err)` or discards) and `Transaction::await()` — do not mix with discarded
 *   `execute("…")` coroutine awaiters (they are not driven there). In coroutines, use only
 *   `co_await` overloads and `with_transaction` / manual `begin` / `commit` / `rollback`.
 * - **`Transaction&` vs `database&`:** `tcp::database` *is-a* `Transaction`; `with_transaction` and
 *   `co_await tr.query` use the same connection. Prefer passing `Transaction&` in helpers so code
 * works with any concrete client type.
 * - **Nested work:** `with_transaction` refuses a nested unit before sending BEGIN. Use `savepoint`,
 *   `release_savepoint` and `rollback_savepoint` within the outer unit.
 * - **READ ONLY:** PostgreSQL still allows writes to **temporary** tables in a read-only
 *   transaction; only non-temporary relations are restricted.
 * - **Errors:** For coroutine bodies, treat `Reply::ok()` as mandatory; on failure either throw
 *   `transaction_abort` (handled scope) or let exceptions propagate (rollback + rethrow).
 *
 * Key features:
 * - Asynchronous I/O using the QB Actor Framework
 * - Support for both plain TCP and SSL/TLS connections
 * - Comprehensive transaction management
 * - Prepared statement caching for performance
 * - Detailed error reporting and handling
 *
 * @see qb::pg::detail::Database
 * @see qb::pg::detail::Transaction
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <qb/io/async.h>
#include <qb/io/async/tcp/connector.h>
#include <qb/io/crypto.h>
#include <qb/io/reconnect.h>
#ifdef QB_HAS_SSL
#include <qb/io/tcp/ssl/socket.h>
#endif
#include <qb/system/allocator/pipe.h>
#include <qb/system/cpu.h> // qb::scope_guard
#include <qb/system/endian.h>
#include <qb/system/parse.h> // qb::to_number (locale-free, non-throwing)

// P1-1: Socket includes for keepalive support
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

#include "./commands.h"
#include "./pg_reply.h"
#include "./transaction.h"

/**
 * @brief Maximum length for attribute names in PostgreSQL protocol
 *
 * Defines the maximum length in bytes for attribute names when parsing
 * PostgreSQL protocol messages. This limit helps prevent buffer overflow
 * attacks and ensures efficient memory usage.
 */
constexpr const uint32_t ATTRIBUTE_NAME_MAX = 1024; // 1 KB

/**
 * @brief Maximum length for attribute values in PostgreSQL protocol
 *
 * Defines the maximum length in bytes for attribute values when parsing
 * PostgreSQL protocol messages. This larger limit accommodates typical
 * PostgreSQL data values while preventing excessively large allocations.
 */
constexpr const uint32_t ATTRIBUTE_VALUE_MAX = 1024 * 1024; // 1 MB

/**
 * @brief Checks if a character is a control character
 *
 * Used during attribute parsing to validate input and ensure security.
 * Control characters are generally not allowed in attribute names or values
 * as they may indicate malformed or malicious input.
 *
 * @param c Character to check
 * @return true if the character is a control character (ASCII 0-31 or 127)
 */
inline bool
is_control(int c) {
    return ((c >= 0 && c <= 31) || c == 127);
}

/**
 * @brief Parses header attributes from a PostgreSQL protocol message
 *
 * Parses a buffer of header attributes into a case-insensitive map.
 * This function is primarily used during SCRAM authentication to process
 * challenge-response data between client and server.
 *
 * Features:
 * - Supports both quoted and unquoted attribute values
 * - Handles attribute separators (comma and semicolon)
 * - Enforces size limits to prevent buffer overflows
 * - Validates input to reject control characters
 * - Properly handles whitespace according to the PostgreSQL protocol
 *
 * @param ptr Pointer to the buffer containing attributes
 * @param len Length of the buffer
 * @return Case-insensitive map of attribute names to values
 * @throws std::runtime_error If parsing fails due to control characters or exceeding
 * size limits
 */
qb::icase_unordered_map<std::string> parse_header_attributes(const char *ptr, const size_t len);

namespace qb::protocol {

/**
 * @brief PostgreSQL protocol implementation for the QB actor framework
 *
 * Handles the message framing and parsing according to the PostgreSQL
 * wire protocol specification. This class is responsible for:
 *
 * - Extracting complete messages from the input stream
 * - Managing protocol state between messages
 * - Forwarding complete messages to the appropriate handlers
 * - Implementing the PostgreSQL message format requirements
 *
 * The protocol handler processes the incoming byte stream and constructs
 * well-formed PostgreSQL protocol messages. It maintains internal state
 * to handle partial messages that arrive in multiple network packets.
 *
 * @tparam IO_ I/O handler type that provides input/output stream access
 */
template <typename IO_>
class pgsql final : public qb::io::async::AProtocol<IO_> {
public:
    /**
     * @brief PostgreSQL protocol message type
     *
     * Represents a complete PostgreSQL protocol message including
     * message type, length, and payload data.
     */
    using message = std::unique_ptr<pg::detail::message>;

private:
    message     message_;        ///< Current message being processed
    std::size_t frame_size_ = 0; ///< Validated size including the tag, or zero while waiting for the header

    /// Where the input starts: its address when it is one run of octets (qb's pipe, a string, a vector), copied as such.
    /// Any other input -- a deque, elements wider than an octet -- is read through its iterator, as it converts to char.
    template <typename It>
    static auto
    octets(It begin) noexcept {
        using octet                = std::remove_const_t<std::remove_reference_t<decltype(*begin)>>;
        constexpr bool is_an_octet = std::is_same_v<octet, char> || std::is_same_v<octet, unsigned char> || std::is_same_v<octet, signed char>;
        if constexpr (std::contiguous_iterator<It> && is_an_octet)
            return reinterpret_cast<const char *>(std::to_address(begin));
        else
            return begin;
    }

public:
    pgsql() = delete;

    /**
     * @brief Constructs a PostgreSQL protocol handler
     *
     * Initializes the protocol handler with a reference to the I/O
     * subsystem that provides access to input and output streams.
     *
     * @param io Reference to the I/O handler
     */
    explicit pgsql(IO_ &io) noexcept
        : qb::io::async::AProtocol<IO_>(io) {}

    /**
     * @brief Copy data from input iterator to output iterator
     *
     * Helper method to copy data between iterators with a maximum limit.
     * Used internally for buffer management and message construction.
     *
     * @tparam InputIter Input iterator type
     * @tparam OutputIter Output iterator type
     * @param in Start of input range
     * @param end End of input range
     * @param max Maximum number of items to copy
     * @param out Output iterator
     * @return InputIter Iterator after the last copied element
     */
    template <typename InputIter, typename OutputIter>
    InputIter
    copy(InputIter in, InputIter end, size_t max, OutputIter out) {
        for (size_t i = 0; i < max && in != end; ++i) {
            *out++ = *in++;
        }
        return in;
    }

    /**
     * @brief Calculate the size of a complete PostgreSQL message
     *
     * The pipe retains the entire prefix until a complete frame is consumed. Decode the length once, and copy the frame
     * once, when its last octet is here (Huly QB-1410): never reserve a body from the wire length alone. A handler can
     * retain its message after the pipe advances. A frame there is no memory for ends the link, as an invalid one does,
     * and what waited is told (Huly QB-1284).
     *
     * @return The frame size including the tag; zero if the frame is incomplete or invalid. A frame over the io's
     *         limit gives its size as soon as its header is here, with no message behind it: the io refuses that size.
     */
    std::size_t
    getMessageSize() noexcept final {
        constexpr std::size_t tag_size    = sizeof(qb::pg::byte);
        constexpr std::size_t header_size = tag_size + sizeof(qb::pg::uinteger);
        const auto           &in          = this->_io.in();
        const auto            available   = static_cast<std::size_t>(in.size());
        auto                  first       = octets(in.begin());
        if (!frame_size_) {
            if (available < header_size)
                return 0;

            // The wire length includes its own field, but excludes the preceding tag.
            qb::pg::uinteger network_len;
            std::copy_n(first + tag_size, sizeof(network_len), reinterpret_cast<char *>(&network_len));
            const auto wire_len = qb::endian::from_big_endian(network_len);
            if (wire_len < sizeof(network_len) || wire_len > qb::pg::PG_PROTOCOL_MAX_MESSAGE_BYTES) {
                QB_LOG_CRIT("[pgsql] Invalid wire message length " << wire_len << " (must be 4.." << qb::pg::PG_PROTOCOL_MAX_MESSAGE_BYTES
                                                                   << "); dropping connection");
                // The I/O layer disposes the connection and notifies pending queries and connect awaiters.
                reset();
                this->not_ok();
                return 0;
            }
            // What a peer sends before AuthenticationOk is short: longer than libpq takes there, it is refused from its
            // header, and nothing of it is collected. The length is asked first: a session's frames pay one comparison.
            if (wire_len > qb::pg::PG_STARTUP_MAX_MESSAGE_BYTES) [[unlikely]] {
                if constexpr (requires { this->_io.startup_refuses_length_(*first, wire_len); }) {
                    if (this->_io.startup_refuses_length_(*first, wire_len)) {
                        reset();
                        this->not_ok();
                        return 0;
                    }
                }
            }
            frame_size_ = tag_size + wire_len;
        }

        // qb-io counts the tag too. Check as soon as the length is known and again if the
        // application lowers the limit while the frame is arriving. Standalone framers may have no limit.
        // The limit is the one qb-io judges the size with: asked of the io's qb-io base, whatever the program's class
        // declares under that name (netstring.h and varint.h ask it so), and of the io itself when it has no such base.
        if constexpr (requires { static_cast<std::size_t>(qb::io::async::detail::io_base(this->_io).max_message_size()); }) {
            const auto limit = static_cast<std::size_t>(qb::io::async::detail::io_base(this->_io).max_message_size());
            if (frame_size_ > limit) {
                QB_LOG_CRIT("[pgsql] Wire message size " << frame_size_ << " exceeds configured limit " << limit << "; dropping connection");
                const auto refused_size = frame_size_;
                reset();
                // qb-io owns this refusal: a size above its limit sets message_too_large.
                // Returning it before the body arrives avoids buffering an oversized frame.
                return refused_size;
            }
        }
        if (available < frame_size_)
            return 0;
        try {
            if (!message_)
                message_.reset(new pg::detail::message(first, first + frame_size_));
        } catch (...) {
            QB_LOG_CRIT("[pgsql] no memory for a message of " << frame_size_ << " octets; dropping connection");
            reset();
            this->not_ok();
            return 0;
        }
        return frame_size_;
    }

    /**
     * @brief Handle a complete PostgreSQL message
     *
     * Called by the protocol framework when a complete message has been
     * received and parsed according to the PostgreSQL protocol rules.
     *
     * This method:
     * 1. Validates the connection state, and that a message is behind the size
     * 2. Resets the message read pointer
     * 3. Forwards the complete message to the I/O handler for processing
     * 4. Resets the protocol state to prepare for the next message
     *
     * @param size Size of the message (unused in this implementation)
     */
    void
    onMessage(std::size_t) noexcept final {
        // No message: a loop that does not judge the sizes it is given took the one of a refused frame.
        if (!message_) [[unlikely]]
            this->not_ok();
        if (!this->ok()) {
            reset();
            return;
        }

        message_->reset_read();
        // This is a noexcept boundary: a message handler that throws would call
        // std::terminate. A hostile or misconfigured server can make on_authentication
        // throw before the connection is established (a SCRAM server-first that is not
        // RFC 5802's, an iteration count out of bounds, PBKDF2; an unsupported auth
        // method is a refusal, never a throw). Contain any
        // handler exception and mark the protocol invalid so the I/O layer disposes and
        // fires event::disconnected, whose handler fails pending queries and resumes a
        // pending connect awaiter with false.
        try {
            this->_io.on(std::move(message_));
        } catch (std::exception const &e) {
            QB_LOG_CRIT("[pgsql] exception in message handler, dropping connection: " << e.what());
            this->not_ok();
        } catch (...) {
            QB_LOG_CRIT("[pgsql] unknown exception in message handler, dropping connection");
            this->not_ok();
        }
        reset();
    }

    /**
     * @brief Reset the protocol state
     *
     * Prepares the protocol handler for the next message by resetting
     * internal state variables. This ensures that each new message is
     * processed from a clean initial state.
     */
    void
    reset() noexcept final {
        frame_size_ = 0;
        message_.reset();
    }
};

} // namespace qb::protocol

namespace qb::pg {

/**
 * @brief The reconnection backoff: qb-io's shared `qb::io::reconnect_policy` (`qb/io/reconnect.h`).
 *
 * The same type as `qb::redis::RetryPolicy` and `qb::http::RetryPolicy` (Huly QB-111): exponential backoff
 * from `initial_delay` by `multiplier` up to `max_delay`, jittered by a quarter either way, `max_attempts`
 * per run (-1 = unlimited), `on_retry(attempt, next_delay)` before each wait -- it may destroy the connection (see
 * `Database::on_connected()`). Its `connect_timeout` bounds
 * each attempt WHOLE, from its beginning to `ready` -- the transport, the wait for the previous link's end and the
 * handshake under one clock, never started again for a step; zero or less (the default) means the connection's own
 * `connect_timeout`, else 10 s. An attempt begun while the previous link's teardown is owed or running -- from a
 * callback of that link -- connects its transport, then waits for that teardown before it installs the link,
 * inside that bound: the wait ends when the callback returns, or the attempt at its deadline (Huly QB-1284). Used by
 * `connect_with_retry()` and `enable_auto_reconnect()`.
 */
using RetryPolicy = ::qb::io::reconnect_policy;

/**
 * @brief What a `qb::pg::notification` carries (Huly QB-111).
 */
enum class notification_kind : std::uint8_t {
    notify, ///< a NOTIFY the server delivered: `server_backend_pid`, `channel` and `payload` are set
    gap,    ///< a gap marker: notifications were lost at this point of the stream; `gap` says why and how many
};

/**
 * @brief Asynchronous payload from PostgreSQL NOTIFY (after LISTEN on the same or another session).
 *
 * Delivered on the I/O thread when a `NotificationResponse` is received; see
 * `tcp::notify_cb_consumer` / `tcp::notify_co_consumer`, or `database::on_incoming_notify`. In a
 * `notify_co_consumer`'s stream an element can also be a gap marker (`kind == notification_kind::gap`):
 * PostgreSQL does not replay the NOTIFYs a session missed, so the stream says where it has a hole --
 * after a reconnection (`gap.reason == qb::io::gap_reason::reconnect`) or where the consumer's own queue
 * was full (`overflow`, `gap.lost` notifications dropped) -- and the reader resynchronises from its
 * source of truth.
 */
struct notification {
    int                server_backend_pid{};
    std::string        channel;
    std::string        payload;
    notification_kind  kind = notification_kind::notify; ///< a NOTIFY, or a gap marker (Huly QB-111)
    ::qb::io::gap_info gap{};                            ///< why and how much was lost; meaningful when `kind == gap`
};

namespace detail {
using namespace qb::io;
using namespace qb::pg;

/**
 * @brief Validate the SCRAM server nonce against the client nonce (RFC 5802 §5.1).
 *
 * In SCRAM-SHA-256 the server echoes the client's nonce and appends its own, so the
 * combined nonce in the server-first message MUST begin with the exact nonce the
 * client sent AND be strictly longer (the server has to contribute entropy). A
 * server — or a man-in-the-middle — that fails this is not replaying our own first
 * message faithfully, so the exchange must be aborted before deriving any proof.
 *
 * @param client_nonce The nonce this client generated and sent (`r=` in client-first).
 * @param server_nonce The combined nonce returned by the server (`r=` in server-first).
 * @return true iff server_nonce starts with client_nonce and is longer.
 */
[[nodiscard]] inline bool
scram_server_nonce_extends_client(std::string_view client_nonce, std::string_view server_nonce) noexcept {
    return !client_nonce.empty() && server_nonce.size() > client_nonce.size() && server_nonce.starts_with(client_nonce);
}

/// Hard upper bound on the SCRAM-SHA-256 iteration count this client will honour.
/// PostgreSQL's server default is 4096; this is ~244x that. The count is
/// server-controlled and feeds PBKDF2 SYNCHRONOUSLY on the I/O event-loop thread,
/// so an unbounded value (e.g. i=2147483647 => ~minutes of HMAC) would stall every
/// actor on the core — a trivial denial of service from a hostile or MITM'd server.
inline constexpr int kMaxScramIterations = 1'000'000;

/**
 * @brief Parse and bound-check a SCRAM server-first `i=` iteration count.
 *
 * Accepts only a canonical base-10 integer in [1, ::qb::pg::kMaxScramIterations].
 * Rejects a missing/empty, non-numeric, overflowing, non-positive, or absurdly
 * large value — the last being the denial-of-service guard documented on
 * ::qb::pg::kMaxScramIterations.
 *
 * @param text The raw `i=` attribute value from the SCRAM server-first message.
 * @return The validated iteration count.
 * @throws error::connection_error if @p text is malformed or out of range.
 */
[[nodiscard]] inline int
scram_validate_iteration_count(std::string_view text) {
    const auto parsed = qb::to_number<int>(text);
    if (!parsed || *parsed < 1 || *parsed > kMaxScramIterations) {
        throw error::connection_error("SCRAM iteration count missing, malformed, or out of range");
    }
    return *parsed;
}

#ifdef QB_HAS_SSL
/// A base64 text as RFC 4648 writes it: the 64 letters, `=` only as the last one or two of a length that is a multiple of
/// four -- what a SCRAM salt is (Huly QB-1286).
[[nodiscard]] inline bool
scram_strict_base64(std::string_view text) noexcept {
    if (text.empty() || text.size() % 4 != 0)
        return false;
    std::size_t pad = 0;
    while (pad < 2 && text[text.size() - 1 - pad] == '=')
        ++pad;
    for (std::size_t i = 0; i < text.size() - pad; ++i) {
        const char c = text[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/'))
            return false;
    }
    return true;
}

/// RFC 5802's server-first-message, read exactly: `r=` the nonce, `s=` the salt, `i=` the count, in that order --
/// extensions may follow --; a mandatory extension `m=` the client does not understand fails the exchange (section
/// 5.1); the salt strict base64 (never empty); the count a decimal number with no leading zero, within
/// kMaxScramIterations. A message that fails it is refused before anything is computed or sent (Huly QB-1286).
struct scram_server_first {
    std::string                nonce;
    std::vector<unsigned char> salt;
    int                        iterations = 0;
};
[[nodiscard]] inline scram_server_first
scram_read_server_first(std::string_view text) {
    if (text.substr(0, 2) == "m=")
        throw error::connection_error("SCRAM: the server-first message carries a mandatory extension (m=) this client does not understand");
    std::array<std::string_view, 3> fields; // the three it reads: nothing is kept of the extensions behind them (Huly QB-1378)
    std::size_t                     found = 0;
    for (std::size_t from = 0; found < fields.size();) {
        const auto comma = text.find(',', from);
        fields[found++]  = text.substr(from, comma == std::string_view::npos ? std::string_view::npos : comma - from);
        if (comma == std::string_view::npos)
            break;
        from = comma + 1;
    }
    if (found < fields.size() || fields[0].substr(0, 2) != "r=" || fields[1].substr(0, 2) != "s=" || fields[2].substr(0, 2) != "i=")
        throw error::connection_error("SCRAM: a server-first message that is not r=, s=, i= in that order");
    scram_server_first out;
    out.nonce             = std::string{fields[0].substr(2)};
    const auto salt_text  = fields[1].substr(2);
    const auto count_text = fields[2].substr(2);
    if (!scram_strict_base64(salt_text))
        throw error::connection_error("SCRAM: the server's salt is not base64");
    out.salt = qb::crypto::base64_decode(std::string{salt_text}); // strict base64 is never empty: at least one byte
    if (!count_text.empty() && count_text.front() == '0')
        throw error::connection_error("SCRAM iteration count missing, malformed, or out of range");
    out.iterations = scram_validate_iteration_count(count_text);
    return out;
}
#endif // QB_HAS_SSL

/**
 * @brief Escape a SCRAM `saslname` (RFC 5802): `=` -> `=3D`, `,` -> `=2C`.
 *
 * The `n=<username>` field in the SCRAM client-first message uses the `saslname`
 * production, where `,` and `=` must be percent-style escaped (and `=3D` must be
 * applied before `=2C` so the inserted `=` is not re-escaped). PostgreSQL ignores
 * the SCRAM `n=` (it authenticates the startup-packet user), but a role name
 * containing a comma/equals would otherwise emit a malformed client-first message
 * that a strict RFC-5802 parser (proxy/pooler/non-PG server) rejects.
 */
[[nodiscard]] std::string scram_escape_saslname(std::string_view name);

/**
 * @brief Opportunistic-TLS (STARTTLS) negotiator for the PostgreSQL protocol.
 *
 * Plugs into `qb::io::async::tcp::starttls_connect`. After the cleartext TCP connect,
 * it sends the 8-byte **SSLRequest** packet (int32 length = 8, int32 request code =
 * 80877103 / `0x04D2162F`, big-endian) and reads the single-byte server reply:
 *   - `'S'` → upgrade: the connector then performs the TLS handshake asynchronously.
 *   - anything else (`'N'`, EOF, error) → fail: a secure database **requires** TLS
 *     (use the plain `tcp::database` for cleartext). This drops the old, broken `'N'`
 *     fallback that produced an unusable handle-less `ssl::socket`.
 *
 * All I/O is non-blocking; the connector drives the readiness events.
 */
struct postgres_ssl_negotiator {
    static constexpr bool enabled = true;

    /**
     * @brief Build the 8-byte PostgreSQL SSLRequest packet (big-endian).
     *
     * Layout: int32 length = 8, int32 request code = 80877103 (`0x04D2162F`).
     *
     * @return The serialized SSLRequest bytes ready to write on the cleartext socket.
     */
    static std::array<std::uint8_t, 8> make_request() noexcept;

    std::array<std::uint8_t, 8> request_{make_request()};
    std::size_t                 written_{0};
    std::uint8_t                verdict_{0};
    bool                        got_verdict_{false};

    /**
     * @brief Drive one step of the STARTTLS negotiation on a ready socket.
     *
     * Non-blocking state machine called by the connector on each readiness event:
     *   1. write the remaining SSLRequest bytes,
     *   2. read the single-byte server verdict,
     *   3. decide: `'S'` -> upgrade to TLS, anything else / EOF / error -> fail
     *      (a secure database requires TLS).
     *
     * @param sock The cleartext socket connected to the server (not yet upgraded).
     * @param revents Readiness flags from the event loop (unused; the phase is tracked
     *        internally).
     * @return The next `starttls_action`: `want_write` / `want_read` to be polled again,
     *         `upgrade` to start the TLS handshake, or `fail` to abort the connect.
     */
    qb::io::async::tcp::starttls_action advance(qb::io::tcp::socket &sock, int revents) noexcept;
};

template <typename QB_IO_, typename NotifyDerived>
class Database;

/**
 * @brief What a connection shares with the handshake sessions it hands out (Huly QB-111).
 *
 * Held by `shared_ptr`, so a session copied out of its hook and kept past the connection reads a gate
 * that says "over" instead of a freed connection.
 */
struct handshake_gate {
    std::uint64_t live      = 0;     ///< the id of the handshake writing on the link now; 0: none
    bool          admitting = false; ///< a session is queueing a query: the connection admits it while not ready
};

/**
 * @brief The handshake hook's write handle (`database::set_handshake`, Huly QB-111).
 *
 * While a connection is not `ready` it refuses every query submitted through it (`connection is not
 * established`), so a hook cannot use the connection itself; it is handed this session instead. The
 * session queues on the connection's link only while the handshake it was made for runs: a copy kept
 * past the hook, or used after the link dropped, fails every query with "handshake over" -- no other
 * coroutine can slip a query past the gate while the hook is suspended. Its queries run before any user
 * query of the new session, in the order they are awaited.
 */
class handshake_session {
public:
    /** @brief Simple-query protocol (`Reply<resultset>`), like `database::execute(sql)`. */
    [[nodiscard]] pg_reply_awaiter<resultset>
    execute(std::string_view sql) {
        return admitted<resultset>([sql = std::string(sql)](Transaction &root, pg_coro_complete<resultset> complete) {
            root.execute(std::string_view(sql), answers_with_rows(complete), answers_with_error(complete));
        });
    }

    /** @brief Same as `execute(sql)`. */
    [[nodiscard]] pg_reply_awaiter<resultset>
    query(std::string_view sql) {
        return execute(sql);
    }

    /**
     * @brief Prepare a named statement on the new session (`Reply<PreparedQuery>`), like
     *        `database::prepare(name, sql, types)` -- the statements a session needs are prepared here.
     */
    [[nodiscard]] pg_reply_awaiter<PreparedQuery>
    prepare(std::string_view name, std::string_view sql, type_oid_sequence types = {}) {
        return admitted<PreparedQuery>([n = std::string(name), q = std::string(sql),
                                        t = std::move(types)](Transaction &root, pg_coro_complete<PreparedQuery> complete) mutable {
            root.prepare(std::string_view(n), std::string_view(q), std::move(t), answers_with_query(complete), answers_with_error(complete));
        });
    }

    /** @brief Execute a statement prepared on this session (`Reply<resultset>`). */
    [[nodiscard]] pg_reply_awaiter<resultset>
    execute(std::string_view name, QueryParams &&params) {
        return admitted<resultset>(
            [n = std::string(name), p = std::move(params)](Transaction &root, pg_coro_complete<resultset> complete) mutable {
                root.execute(std::string_view(n), std::move(p), answers_with_rows(complete), answers_with_error(complete));
            });
    }

    /** @brief Whether this session may still queue: its handshake is the one running on the link. */
    [[nodiscard]] bool
    live() const noexcept {
        return _gate && _id != 0 && _gate->live == _id;
    }

private:
    template <typename, typename>
    friend class Database;

    handshake_session(Transaction &root, std::shared_ptr<handshake_gate> gate, std::uint64_t id) noexcept
        : _root(&root)
        , _gate(std::move(gate))
        , _id(id) {}

    /// The awaiter of one query: queued through the gate when awaited, or failed when the handshake is over.
    template <typename Payload, typename Queue>
    [[nodiscard]] pg_reply_awaiter<Payload>
    admitted(Queue &&queue) {
        return pg_reply_awaiter<Payload>{[root = _root, gate = _gate, id = _id,
                                          queue = std::forward<Queue>(queue)](pg_coro_complete<Payload> complete) mutable {
            if (!gate || id == 0 || gate->live != id) {
                complete(::qb::pg::Reply<Payload>::failure(error::connection_error("handshake over")));
                return;
            }
            gate->admitting = true;
            auto admitted   = qb::scope_guard([&gate] { gate->admitting = false; });
            queue(*root, std::move(complete));
        }};
    }

    Transaction                    *_root;
    std::shared_ptr<handshake_gate> _gate;
    std::uint64_t                   _id;
};

/**
 * @brief PostgreSQL database client implementation
 *
 * Core implementation of the PostgreSQL client that handles connection
 * establishment, authentication, and query execution. This class provides
 * the foundation for asynchronous database operations with PostgreSQL.
 *
 * Key features:
 * - Asynchronous TCP/IP connection management
 * - Multiple authentication methods support (Cleartext, MD5, SCRAM-SHA-256)
 * - Transaction management (inherited from Transaction class)
 * - Query execution and result processing
 * - Prepared statement caching and execution
 * - Event-driven message handling
 *
 * The Database class inherits from both the TCP client base class for network
 * connectivity and the Transaction class for query and transaction management.
 *
 * @tparam QB_IO_ I/O handler type that provides networking capabilities
 * @tparam NotifyDerived CRTP notify consumer type (`void` for plain `database`); receives NOTIFY via
 *         `consume_pg_notify` / `deliver_pg_notify`. See `notify_consumer`, `notify_cb_consumer` and
 *         `notify_co_consumer`.
 */
template <typename QB_IO_, typename NotifyDerived = void>
class Database
    : public qb::io::async::tcp::client<Database<QB_IO_, NotifyDerived>, QB_IO_, void>
    , public Transaction {
public:
    /**
     * @brief PostgreSQL protocol handler type
     *
     * Type alias for the protocol handler used by this database client.
     */
    using pg_protocol = qb::protocol::pgsql<Database<QB_IO_, NotifyDerived>>;
    friend pg_protocol; // startup_refuses_length_()

private:
    using transport_client = qb::io::async::tcp::client<Database<QB_IO_, NotifyDerived>, QB_IO_, void>;

    connection_options   conn_opts_;      ///< The options, as the last connect (or the constructor) was given them
    client_options_type  client_opts_;    ///< Client-supplied startup options (sent in the StartupMessage)
    client_options_type  server_params_;  ///< Server-reported ParameterStatus cache (NOT echoed back at connect)
    integer              serverPid_{};    ///< Server process ID
    integer              serverSecret_{}; ///< Server secret for protocol operations
    PreparedQueryStorage storage_;        ///< Storage for prepared statements

public:
    /// The handshake hook: `true` lets the new connection become ready, `false` refuses it for good.
    using handshake_hook = std::function<qb::io::async::task<bool>(handshake_session &)>;

private:
    // --- The reconnect contract (Huly QB-111; qb/io/reconnect.h) ----------------------------------
    /// How establish_() runs its attempts.
    enum class run_mode : std::uint8_t {
        single,   ///< a plain connect(): one attempt, and its failure is the link's cause
        run,      ///< connect_with_retry(): the policy's attempts, spent = retries_exhausted
        recovery, ///< the reconnection run of a lost ready connection: `reconnecting` between attempts
    };

    /// How one connection attempt -- the transport, then the handshake -- ended.
    enum class attempt_outcome : std::uint8_t {
        ready,            ///< the connection is ready on the new link
        transport_failed, ///< no link, a lost link, a startup the server failed, a deadline: another attempt may follow
        refused,          ///< the server (SQLSTATE class 28, 3D000), the authentication check or the hook refused it
        cancelled,        ///< superseded (disconnect(), a new connect(), destruction): the new owner decides
    };

    /// The protocol's own handshake on a link: authentication, then the first ReadyForQuery.
    enum class startup_outcome : std::uint8_t { pending, up, refused, failed };

    /// What the attempt waits on while the protocol handshake runs: settled by the message handlers, by
    /// the link's loss and by the destructor -- shared, so a settle after destruction finds no freed object.
    struct startup_slot {
        startup_outcome         outcome = startup_outcome::pending;
        std::coroutine_handle<> waiter{};

        void
        settle(startup_outcome value) noexcept {
            if (outcome != startup_outcome::pending)
                return;
            outcome = value;
            if (auto h = std::exchange(waiter, {}))
                qb::io::async::resume_via_current(h);
        }
    };

    /// The LISTEN replay queued at AuthenticationOk, awaited by the handshake once its hook returned.
    struct replay_slot {
        bool                           done = false;
        error::connection_error        destroyed{"database destroyed"};
        std::optional<error::db_error> error{};
        std::coroutine_handle<>        waiter{};

        void
        settle(std::optional<error::db_error> failure) noexcept {
            if (done)
                return;
            done  = true;
            error = std::move(failure);
            if (auto h = std::exchange(waiter, {}))
                qb::io::async::resume_via_current(h);
        }
    };

    /// Awaits a startup or replay slot; the frame holds the slot, never the connection. A frame destroyed while it
    /// waits takes its handle back out of the slot: the slot outlives the frame -- the connection shares it -- and
    /// its next settle(), the one ~Database makes, queued the freed frame for resumption (Huly QB-1246).
    template <typename Slot>
    struct slot_awaiter {
        std::shared_ptr<Slot>   slot;
        std::coroutine_handle<> parked{}; ///< this frame, while it waits in the slot

        explicit slot_awaiter(std::shared_ptr<Slot> s) noexcept
            : slot(std::move(s)) {}
        slot_awaiter(slot_awaiter const &)            = delete;
        slot_awaiter &operator=(slot_awaiter const &) = delete;
        ~slot_awaiter() {
            if (parked && slot->waiter == parked)
                slot->waiter = {};
        }

        [[nodiscard]] bool
        await_ready() const noexcept {
            if constexpr (std::is_same_v<Slot, startup_slot>)
                return slot->outcome != startup_outcome::pending;
            else
                return slot->done;
        }
        void
        await_suspend(std::coroutine_handle<> h) noexcept {
            qb::io::async::track_suspension(h, "pgsql handshake");
            parked       = h;
            slot->waiter = h;
        }
        void
        await_resume() noexcept {
            parked = {};
        }
    };

    /// Where a connect() reports: its awaiter's coroutine.
    struct connect_completion {
        std::coroutine_handle<> waiter{};
        bool                    ok = false;

        void
        settle(bool value) {
            ok = value;
            if (auto h = std::exchange(waiter, {}))
                qb::io::async::resume_via_current(h);
        }
    };

    /// The options a connect form was given, kept by its call -- the awaiter, a run's frame -- until its lifecycle begins
    /// (begin_lifecycle_()), which installs them: a call made now and awaited later connects under its own, whatever
    /// another call was given meanwhile, and one that is refused changes nothing of the connection (Huly QB-1284).
    struct given_options {
        connection_options options;
        std::uint64_t      keepalive_asks = 0; ///< `_keepalive_asks` when the call was made: an enable_keepalive() since holds over them
    };

    /// The read dispatch of this connection: `on` while one of its handlers is on the stack; `refused` when the
    /// exception of a refusal's callback left process_query() under it -- the handler's return, if it contains that
    /// exception, owes the queue its next step. on(message) puts back what it found, however it is left.
    enum class dispatch_state : std::uint8_t { off, on, refused };
    std::optional<RetryPolicy> _reconnect_policy{};
    /// What the application gave and the connection called for the last time under one of its own calls (Huly QB-1351).
    ended_callables          _ended;
    qb::io::connection_state _state         = qb::io::connection_state::idle;
    qb::io::down_reason      _down_reason   = qb::io::down_reason::user;
    qb::io::down_reason      _loss_cause    = qb::io::down_reason::peer; ///< why the last link went away
    qb::io::down_reason      _drop_cause    = qb::io::down_reason::peer; ///< what drop_link_() named, until that link's on(disconnected)
    bool                     _session_live  = false;                     ///< an authenticated protocol session runs on the installed link
    bool                     _link_open     = false;                     ///< a link is installed and its teardown has not begun
    bool                     _link_ending   = false;                     ///< the last link's teardown is owed or running: no install yet
    bool                     _cause_set     = false;                     ///< the client named _loss_cause before it dropped the link
    bool                     _server_failed = false;                     ///< the server's error ended this session: its link's loss keeps it
    bool                     _session_ready = false;                     ///< the installed link reached ready: its loss fires on_disconnected
    bool                     _recovering    = false;                     ///< a reconnection run is in progress (is_reconnecting())
    bool                     _stay_down     = false;                     ///< disconnect() on a client already down: no run before connect()
    bool                     _error_stale   = false;                     ///< a connect() began; error() is still an earlier lifecycle's
    dispatch_state           _dispatching   = dispatch_state::off;       ///< the read dispatch of this connection
    await_frame             *_await_frames  = nullptr;                   ///< the await() records open (await_frame)
    std::uint64_t            _session_ends  = 0;                         ///< sessions ended: a live link lost, a client's end
    std::uint64_t            _ready_times   = 0;                         ///< sessions begun: enter_ready_()
    std::uint64_t            _block_ends    = 0;                         ///< transaction blocks seen end: hook_block_ends()
    std::uint64_t            _lost_block    = 0;                         ///< sessions ended when a plain block was lost with one; 0: none
    plain_end                _lost_how      = plain_end::none;           ///< how that block ended: its end never sent, or sent unanswered
    /// What the session's end finds of a string answered before it, its ReadyForQuery not read: by the server's FATAL, or by
    /// the ROLLBACK that answers the COMMIT of a failed block, the server going on with the string; and, from the tag of a BEGIN
    /// that follows the end of a watched block in its string, that end, should a later statement fail (Huly QB-1283).
    std::optional<ends_found> _ends_answered{};
    plain_end                 _in_flight_end = plain_end::none; ///< the end the query in flight carried at the session's end
    /// standard_conforming_strings and the client encoding as the session last reported them; nothing for one it never did.
    detail::reported_settings _settings{};
    /// Kept when one of the two is reported while a string is in flight: what the session had reported when that string was
    /// sent, which it is read with (settings_in_flight_()) (Huly QB-1283).
    detail::reported_settings _settings_sent{};
    bool                      _settings_kept = false; ///< `_settings_sent` is the query in flight's
    /// Kept when the answer of a string in flight ends or opens a block: the block that string was sent in, from which it is
    /// read whole (sent_in_()) -- what is told of it does not depend on where its answer was cut (Huly QB-1283).
    bool                 _block_kept = false; ///< `_block_sent` is the query in flight's
    detail::block_before _block_sent = detail::block_before::none;
    unsigned             _hooks_told = 0;     ///< hooks of this connection on the stack (tell_())
    bool                 _ever_ready = false; ///< a connection was ready once: the next one follows a gap
    /// Bumped by disconnect(), by every connect() that starts a lifecycle and by every terminal transition:
    /// the run, the attempt and the handshake that captured an older value were superseded and step aside.
    std::uint64_t                   _epoch           = 0;
    std::uint64_t                   _user_down_epoch = 0; ///< the epoch disconnect() left a ready link in
    std::uint64_t                   _lifecycle       = 0; ///< how many lifecycles connect() began (begin_lifecycle_())
    std::uint64_t                   _link_lifecycle  = 0; ///< the lifecycle the installed link belongs to
    std::uint64_t                   _handshake_seq   = 0;
    std::optional<error::db_error>  _found_cause     = std::nullopt; ///< the first cause since the result was made true
    std::size_t                     _failed_in_call  = 0;  ///< a failure of the program's own call: the loop's count then, + 1; else 0
    qb::io::async::detail::run_mark _failed_in_run   = {}; ///< and the run of the program's code a core was in then
    std::shared_ptr<handshake_gate> _gate            = std::make_shared<handshake_gate>();
    std::shared_ptr<startup_slot>   _startup{};
    std::shared_ptr<replay_slot>    _replay{};
    error::db_error                 _refusal{"handshake refused"}; ///< what refused the last handshake
    detail::hook_of<handshake_hook> _hs_hook{};
    /// The server's error that ended this session (`_server_failed`), kept apart from error(): what the link's loss
    /// leaves there, whatever reset error() in between -- a root `await()` (Huly QB-1283).
    error::db_error _server_error{no_error_yet};
    /// The channels listen() / unlisten() / unlisten_all() leave this connection listening on: replayed at
    /// the AuthenticationOk of every new session. A LISTEN written as raw SQL is not in it.
    std::set<std::string, std::less<>>                _listened{};
    std::deque<::qb::pg::notification>                _held_notifications{}; ///< received while handshaking: released at ready
    std::optional<typename QB_IO_::transport_io_type> _adopted{};            ///< connect(dsn, raw_io)'s transport, until its attempt takes it
    bool                                              _raw_listen_seen   = false; ///< a CommandComplete "LISTEN" no API call claimed yet
    bool                                              _raw_listen_logged = false;
    // Observability hooks: empty until set, read only on the cold transitions.
    detail::hook_of<std::function<void()>>                    _on_connected{};
    detail::hook_of<std::function<void(qb::io::down_reason)>> _on_disconnected{};
    detail::hook_of<std::function<void(qb::io::down_reason)>> _on_down{};
    liveness                                                  _alive{liveness::made()};
    /// The liveness a coroutine of this module holds by value, read after each resumption (Transaction::liveness_()).
    [[nodiscard]] liveness
    liveness_(liveness_key) const override {
        return _alive;
    }
    /// The attempts and adoptions waiting to install their link. Shared: a waiter destroyed after the database leaves it.
    struct link_gate {
        std::vector<std::coroutine_handle<>> waiters;
    };
    std::shared_ptr<link_gate> _link_gate{std::make_shared<link_gate>()};

    /**
     * @brief Suspends an attempt or adoption while no link may be installed (link_installable_(): a teardown owed, a callback).
     * @details Installed before, a link went over the one being torn down (`install_link_()` resets what the dispatch
     *          or teardown on the stack reads, QB-1278) or under the callback, whose drain then failed the new session's
     *          work (QB-1283). Resumed from the scheduler's next drain, by `release_link_waiters_()` once nothing holds the
     *          link, or by the attempt's deadline (`await_resume()` false), without which a callback awaiting its own
     *          connect() never returned. Another callback may be on the stack when it runs again: its user awaits it in
     *          a loop. The deadline is the attempt's one deadline, given as an instant: the wait has what the transport
     *          left of it, and starts no clock of its own (Huly QB-1284). Neither copyable nor movable: its place in
     *          the list is its own.
     */
    struct link_free_awaiter {
        using timer = qb::io::async::ScopedTimeout<std::function<void()>>;

        Database                  &_db;
        qb::mono_time              _until; ///< where the attempt's deadline falls
        std::shared_ptr<link_gate> _waiting;
        std::coroutine_handle<>    _self;
        std::unique_ptr<timer>     _deadline;
        bool                       _expired = false;

        link_free_awaiter(Database &db, qb::mono_time until) noexcept
            : _db(db)
            , _until(until) {}
        link_free_awaiter(link_free_awaiter const &)            = delete;
        link_free_awaiter(link_free_awaiter &&)                 = delete;
        link_free_awaiter &operator=(link_free_awaiter const &) = delete;
        link_free_awaiter &operator=(link_free_awaiter &&)      = delete;

        ~link_free_awaiter() {
            if (_waiting && _self)
                std::erase(_waiting->waiters, _self); // a frame destroyed while it waits is never resumed
        }

        bool
        await_ready() const noexcept {
            return _db.link_installable_();
        }

        bool
        await_suspend(std::coroutine_handle<> h) {
            qb::io::async::track_suspension(h, "pgsql link wait");
            _waiting = _db._link_gate;
            _self    = h;
            _waiting->waiters.push_back(h);
            // Owned: a frame destroyed while it waits cancels it. Still in the list when it falls, this frame was
            // neither released nor destroyed; out of it, its resumption is queued already -- never twice. A deadline
            // already past falls at once, here: the frame is in the list, and resumes from the scheduler all the same.
            _deadline = qb::io::async::scoped_callback(std::function<void()>([this] {
                                                           if (std::erase(_waiting->waiters, _self) == 0)
                                                               return;
                                                           _expired = true;
                                                           qb::io::async::resume_via_current(_self);
                                                       }),
                                                       std::chrono::duration_cast<qb::duration>(_until - qb::mono_now()));
            return true;
        }

        /// false: the deadline fell first.
        bool
        await_resume() noexcept {
            _self = {}; // resumed: its place in the list was taken
            _deadline.reset();
            return !std::exchange(_expired, false);
        }
    };

    /**
     * @brief The wait of a run between two attempts: qb-io's `sleep()`, which whatever supersedes the run ends at once.
     * @details `disconnect()` left the connection `down` at once and the run asleep: the coroutine that awaits
     *          `connect_with_retry()` was resumed when the back-off was over -- up to the policy's `max_delay` late --,
     *          and the coroutine of a reconnection run stayed parked as long, after a `disconnect()` as after the
     *          connection's destruction (Huly QB-1283). The connection knows the one wait of its run (`_backoff`) and
     *          lets it go (`release_waits_()`): the run is resumed from the scheduler's next drain and reads there
     *          that it was superseded. Nothing is allocated for a run that is not superseded: the timer is the
     *          sleep's own, held in the run's frame as before, and the connection holds a pointer. A frame destroyed
     *          while it waits takes that pointer back (the connection's token says whether there is still a
     *          connection to take it from); the sleep's own destructor stops its timer.
     */
    struct backoff_awaiter {
        Database                    &_db;
        liveness                     _alive;
        qb::io::async::timer_awaiter _sleep;

        backoff_awaiter(Database &db, liveness alive, qb::duration wait)
            : _db(db)
            , _alive(std::move(alive))
            , _sleep(qb::io::async::sleep(wait)) {}
        // Its destructor takes back what await_suspend() registered: a copy would undo it for the live one (QB-302).
        backoff_awaiter(backoff_awaiter const &)            = delete;
        backoff_awaiter &operator=(backoff_awaiter const &) = delete;
        ~backoff_awaiter() {
            if (_alive.alive() && _db._backoff == this)
                _db._backoff = nullptr; // resumed, or destroyed while it waits: nothing of this frame stays behind
        }

        [[nodiscard]] bool
        await_ready() const noexcept {
            return _sleep.await_ready();
        }

        bool
        await_suspend(std::coroutine_handle<> h) { // awaiter-tracking: recorded last, over the record of the sleep
            _db._backoff = this;
            _sleep.await_suspend(h); // records "sleep" and resumes nothing inline: a timer armed, or the frame queued
            qb::io::async::track_suspension(h, "pgsql back-off"); // what a dump reads of a run between two attempts
            return true;
        }

        void
        await_resume() {
            _sleep.await_resume();
        }

        /// Ends the wait before its time: qb-io's own way for the owner of a sleep (`timer_awaiter::wake()`) -- the
        /// timer is stopped, the frame resumed once from the scheduler's next drain.
        void
        let_go() noexcept {
            _sleep.wake();
        }
    };
    backoff_awaiter *_backoff = nullptr; ///< the wait between two attempts the run is in, if any

    /// What supersedes a run or its attempt -- disconnect(), the connection's destruction -- lets go the wait it is
    /// in: the back-off between two attempts, the transport being made (`transport_awaiter`).
    void
    release_waits_() noexcept {
        if (auto *waiting = std::exchange(_backoff, nullptr))
            waiting->let_go();
        if (auto *waiting = std::exchange(_transport, nullptr))
            waiting->let_go();
    }

    /// What ends the attempt lets go the handshake that waits for its hook: it goes on, and ends the hook. Called
    /// where the attempt's link goes -- its teardown, whatever dropped it: the peer, the deadline, a disconnect() --,
    /// AFTER that link's work was failed, and by the connection's destruction.
    void
    release_hook_() noexcept {
        if (auto *waiting = std::exchange(_hook, nullptr))
            waiting->let_go();
    }

    /// Owned handshake-deadline timer. MUST be a ScopedTimeout (cancelled on destruction),
    /// not a fire-and-forget async::callback: the latter is a self-deleting heap Timeout that
    /// outlives this Database and would dereference a freed `this` if the connection is dropped
    /// within the timeout window (the common case — handshake finishes in ms, the deadline is
    /// seconds). Destroying this member with the Database stops the watcher.
    std::unique_ptr<qb::io::async::ScopedTimeout<std::function<void()>>> connect_deadline_timer_{};

    /// When `NotifyDerived` is `void`, optional handler for `NotificationResponse` (plain `database`).
    detail::hook_of<std::function<void(::qb::pg::notification &&)>> inbound_notify_handler_{};

    /// `on_notice`: every NoticeResponse, with all its fields (Huly QB-108); empty: logged at INFO.
    detail::hook_of<std::function<void(::qb::pg::notice const &)>> notice_handler_{};

    /// Out of line and cold: a notice is rare. An exception escaping the handler is contained and
    /// logged -- it runs inside the protocol handler.
    QB_NOINLINE QB_COLD void
    deliver_notice(::qb::pg::notice const &n) noexcept {
        try {
            notice_handler_->value(n); // replaced while it runs, it waits in `_ended`
        } catch (std::exception const &e) {
            QB_LOG_WARN("[pgsql] on_notice handler threw: " << e.what());
        } catch (...) {
            QB_LOG_WARN("[pgsql] on_notice handler threw a non-std exception");
        }
    }

    template <typename Fn, typename... Args>
    static void
    notify_(Fn &hook, char const *what, Args... args) noexcept {
        if (!hook)
            return;
        try {
            hook(args...);
        } catch (std::exception const &ex) {
            QB_LOG_WARN("[pgsql] " << what << " hook threw: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[pgsql] " << what << " hook threw a non-std exception");
        }
    }

    /// How many sessions of this connection have ended -- a live link lost (a FATAL ends it there), a client's end
    /// (disconnect()): an `await()` under which it moves keeps the connection's word (Huly QB-1283).
    [[nodiscard]] std::uint64_t
    hook_sessions_ended(hook_key) const noexcept override {
        return _session_ends;
    }
    /// How many transaction blocks this connection has seen end (`_block_ends`) (Huly QB-1283).
    [[nodiscard]] std::uint64_t
    hook_block_ends(hook_key) const noexcept override {
        return _block_ends;
    }
    [[nodiscard]] await_frame **
    hook_await_frames(hook_key) noexcept override {
        return &_await_frames;
    }
    [[nodiscard]] std::uint64_t
    hook_sessions_begun(hook_key) const noexcept override {
        return _ready_times;
    }
    [[nodiscard]] ended_callables *
    hook_ended(hook_key) noexcept override {
        return &_ended;
    }
    /// A callable a coroutine of the connection holds for itself. It ends with that coroutine, which may end under a call of
    /// the connection: a callback that runs the loop resumes it.
    template <typename Hook>
    class held_by_frame {
        ended_callables &_ended;
        liveness         _alive;
        Hook            &_hook;

    public:
        held_by_frame(ended_callables &ended, liveness alive, Hook &hook) noexcept
            : _ended(ended)
            , _alive(std::move(alive))
            , _hook(hook) {}
        held_by_frame(held_by_frame const &)            = delete;
        held_by_frame &operator=(held_by_frame const &) = delete;

        ~held_by_frame() {
            Hook last;
            last.swap(_hook);
            if (_alive.alive() && _ended.in_frame())
                _ended.let_go(std::move(last));
        }
    };

protected:
    /// Sets a hook, or takes it off; the one before it ends with the call, its last step, or with the last call of the
    /// connection below it: it may own the last reference to the connection (Huly QB-1351).
    template <typename Hook>
    void
    set_hook_(detail::hook_of<Hook> &kept, std::type_identity_t<Hook> &&hook) {
        const ended_callables::call under{_ended};
        auto                        next = hook ? std::make_shared<detail::kept_hook<Hook>>(std::move(hook)) : nullptr;
        kept.swap(next);
        _ended.let_go(std::move(next));
    }

private:
    /// The same for the reconnection policy, whose `on_retry` it is. Refused its memory, a second one replaced under the same
    /// call of the connection ends here.
    void
    set_policy_(std::optional<RetryPolicy> next) noexcept {
        decltype(RetryPolicy::on_retry) left;
        const ended_callables::call     under{_ended};
        if (_reconnect_policy)
            left.swap(_reconnect_policy->on_retry);
        _reconnect_policy = std::move(next);
        _ended.let_go(std::move(left));
    }

    /// The first cause that reached the connection since its result was last made true (error() left alone), and a failure
    /// written by the program's own call on a ready session -- outside the loop's run, every await() of this connection, its
    /// read dispatch, its drain and its hooks: a statement refused at its turn --, for the await() chained on that call
    /// (hook_failed_in_call()); what a coroutine, a timer or a callback writes is told to its own caller only. Both live as long
    /// as the false result they explain: cleared where the root's result is made true (an await()'s exit, result(true), a
    /// session's ready, prepare_reconnect()); that failure, too, by another call (on_new_command()), the loop, or the next
    /// run of the program's code -- another event handler or tick callback of the core (QB-1283).
    void hook_keep_found_cause(error::db_error const &why, hook_key) noexcept override;
    [[nodiscard]] error::db_error const *
    hook_found_cause(hook_key) const noexcept override {
        return _found_cause ? &*_found_cause : nullptr;
    }
    void
    hook_forget_found_cause(hook_key) noexcept override {
        _found_cause.reset();
        _failed_in_call = 0;
    }
    [[nodiscard]] bool hook_failed_in_call(hook_key) const noexcept override;
    /// What a session's end finds of its blocks: what the query in flight leaves (string_ends_found()); else what a string
    /// answered early left (_ends_answered), read with its query still in flight -- a string the server's FATAL cut is one the
    /// link cut --; else what the last string's tags said, its ReadyForQuery not read.
    [[nodiscard]] ends_found ends_at_session_end_() const;
    /// A session's end, recorded before any callback of the user runs: in EVERY await() frame open on the connection (Huly
    /// QB-1283); its status, a plain block's trace and record, its last block's failure mark, a unit's record, the gate.
    void
    note_session_end_() {
        ++_block_ends; // whatever block was open ended with the session
        const ends_found found = ends_at_session_end_();
        _in_flight_end         = _current_query != nullptr ? found.in_flight : plain_end::none; // read once: that query is told by it
        _ends_answered.reset();
        if (leaves_a_word_(found)) [[unlikely]] // the trace, the record its session's units read
            lose_plain_block_(_session_ends, found);
        _txn_status      = 'I';
        _last_txn_failed = false;
        let_go_block_(found.in_flight);
        _streams->end_session(); // the waiters let go, told what every statement is; each hold goes back with its owner
        for (auto *frame = _await_frames; frame != nullptr; frame = frame->prev)
            if (!frame->failed) {
                frame->failed = true;
                frame->error  = copy_error(_error);
            }
    }

    [[nodiscard]] bool
    hook_connection_ready(hook_key) const noexcept override {
        return _state == qb::io::connection_state::ready;
    }

    /// A hook that reads error() reads the connection's own word, never what a push or a throw wrote over it; and a
    /// hook is a callback the connection calls: what its own push wrote is undone when it has returned. If the hook
    /// destroyed the connection, nothing of it is read here after the hook (the token copied first says so); whether
    /// the CALLER of tell_() survives that is the caller's -- the three hooks `on_connected()` names do (Huly QB-1283).
    template <typename Fn, typename... Args>
    void
    tell_(Fn &hook, char const *what, Args... args) noexcept {
        const ended_callables::frame under{_ended};
        const auto                   alive = _alive;
        restore_error_();
        ++_hooks_told;
        notify_(hook, what, args...);
        if (alive.finished())
            return;
        --_hooks_told;
        restore_error_();
    }

    /// The same for a hook the connection holds, or has none of. Held here too: it may destroy the connection.
    template <typename Hook, typename... Args>
    void
    tell_(detail::hook_of<Hook> &hook, char const *what, Args... args) noexcept {
        if (const auto held = hook)
            tell_(held->value, what, args...);
        else
            restore_error_();
    }

    /// The notify consumer's part of a transition the connection goes through all the same: what it throws is contained.
    template <typename Fn>
    void
    tell_consumer_(Fn &&fn, char const *what) noexcept {
        try {
            consumer_(std::forward<Fn>(fn));
        } catch (std::exception const &ex) {
            QB_LOG_WARN("[pgsql] the notify consumer's " << what << " threw: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[pgsql] the notify consumer's " << what << " threw a non-std exception");
        }
    }

    /// The notify consumer's part of a transition, when the derived class is one.
    template <typename Fn>
    void
    consumer_(Fn &&fn) {
        if constexpr (!std::is_same_v<NotifyDerived, void>) {
            const ended_callables::frame under{_ended};
            ++_hooks_told; // a consumer's hook is a hook: calling_back() counts it, as tell_() counts the others
            const auto told = qb::scope_guard([this] { --_hooks_told; });
            std::forward<Fn>(fn)(*static_cast<NotifyDerived *>(this));
        }
    }

    /// The cause a transport loss the client did not ask for maps to.
    [[nodiscard]] static qb::io::down_reason
    cause_of_(int reason) noexcept {
        using qb::io::async::event::disconnect_reason;
        switch (static_cast<disconnect_reason>(reason)) {
            case disconnect_reason::protocol_error:
            case disconnect_reason::message_too_large:
            case disconnect_reason::buffer_overflow:
                return qb::io::down_reason::protocol;
            default:
                return qb::io::down_reason::peer;
        }
    }

    /// Whether the protocol handshake of the installed link is still waiting for its outcome.
    [[nodiscard]] bool
    startup_pending_() const noexcept {
        return _startup && _startup->outcome == startup_outcome::pending;
    }

    /// Whether a start-up admits a message of type `tag` where it stands (libpq's rule): before AuthenticationOk an
    /// authentication request, an ErrorResponse, a NegotiateProtocolVersion; from AuthenticationOk to the first
    /// ReadyForQuery, BackendKeyData, ParameterStatus, NoticeResponse, NotificationResponse, an ErrorResponse, the ReadyForQuery. The
    /// ReadyForQuery before AuthenticationOk, an authentication request after it and a NegotiateProtocolVersion are let
    /// through to their own refusals (Huly QB-1286).
    [[nodiscard]] bool
    startup_admits_(char tag) const noexcept {
        if (!_session_live)
            return tag == 'R' || tag == 'E' || tag == 'v' || tag == 'Z';
        return tag == 'K' || tag == 'S' || tag == 'N' || tag == 'E' || tag == 'Z' || tag == 'R' || tag == 'v' || tag == 'A';
    }

    /// Whether a message of `length` octets, its length field counted as on the wire, is longer than a start-up reads before
    /// AuthenticationOk: libpq's bounds. The attempt has then failed, from the message's header (Huly QB-1378). A session's
    /// long messages, its rows among them, ask no more than whether it is open.
    [[nodiscard]] bool
    startup_refuses_length_(char tag, std::size_t length) noexcept {
        return !_session_live && startup_refuses_long_message_(tag, length);
    }

    [[nodiscard]] QB_NOINLINE QB_COLD bool
    startup_refuses_long_message_(char tag, std::size_t length) noexcept {
        const std::size_t most = tag == 'E' ? qb::pg::PG_STARTUP_MAX_ERROR_BYTES : qb::pg::PG_STARTUP_MAX_MESSAGE_BYTES;
        if (!startup_pending_() || length <= most)
            return false;
        name_cause_(qb::io::down_reason::protocol); // whatever memory there is for its words
        try {
            if (!startup_admits_(tag)) {
                fail_startup_on_(tag);
                return true;
            }
            const std::string what = (tag == 'R' || tag == 'E' ? "an " : "a ") + backend_message_name_(tag) + " of " + std::to_string(length)
                                     + " octets before AuthenticationOk: too long, " + std::to_string(most) + " at most";
            QB_LOG_CRIT("[pgsql] " << what);
            fail_startup_(error::connection_error{what});
        } catch (...) { // no memory for its words
            _startup->settle(startup_outcome::failed);
        }
        return true;
    }

    /// What is wrong with a NegotiateProtocolVersion; empty when it answers what this link's StartupMessage asked: each name it
    /// gives is a `_pq_.` option of this client (set_startup_option()), which the server does not know and goes on without. This
    /// client asks for protocol 3.0, the oldest: the version field, the newest the server speaks, changes nothing (Huly QB-1378).
    [[nodiscard]] std::string
    negotiation_refusal_(message &msg) const {
        const std::string_view prefix = "_pq_.";
        if (_session_live)
            return "a NegotiateProtocolVersion after AuthenticationOk: a protocol violation";
        if (_auth->negotiated)
            return "a second NegotiateProtocolVersion on this link: a protocol violation";
        integer version = 0, count = 0;
        if (!msg.read(version) || !msg.read(count) || count < 0)
            return "a NegotiateProtocolVersion cut short: a protocol violation";
        if ((version >> 16) != (PROTOCOL_VERSION >> 16))
            return "a NegotiateProtocolVersion for protocol " + std::to_string(version >> 16)
                   + ", and this client asked for 3: a protocol violation";
        std::string name;
        for (integer i = 0; i < count; ++i) {
            if (msg.remaining().find('\0') == std::string_view::npos || !msg.read(name)) // read() takes the message's end for the name's
                return "a NegotiateProtocolVersion cut short: a protocol violation";
            if (name.compare(0, prefix.size(), prefix) != 0 || client_opts_.find(name) == client_opts_.end())
                return "a NegotiateProtocolVersion that names " + name + ", an option this client did not send: a protocol violation";
        }
        if (!msg.remaining().empty())
            return "a NegotiateProtocolVersion that holds more than its " + std::to_string(count) + " names: a protocol violation";
        if (count > 0)
            return {};
        std::string sent;
        for (auto const &option : client_opts_)
            if (option.first.compare(0, prefix.size(), prefix) == 0)
                sent += (sent.empty() ? "" : ", ") + option.first;
        return "a NegotiateProtocolVersion, but this client asked for protocol 3.0 and "
               + (sent.empty() ? std::string{"no protocol option"} : sent + ", none of which it names") + ": a protocol violation";
    }

    /// The name of a backend message type, for the client's own words.
    [[nodiscard]] static std::string
    backend_message_name_(char tag) {
        switch (tag) {
            case 'R':
                return "Authentication";
            case 'K':
                return "BackendKeyData";
            case '2':
                return "BindComplete";
            case '3':
                return "CloseComplete";
            case 'C':
                return "CommandComplete";
            case 'd':
                return "CopyData";
            case 'c':
                return "CopyDone";
            case 'G':
                return "CopyInResponse";
            case 'H':
                return "CopyOutResponse";
            case 'W':
                return "CopyBothResponse";
            case 'D':
                return "DataRow";
            case 'I':
                return "EmptyQueryResponse";
            case 'E':
                return "ErrorResponse";
            case 'V':
                return "FunctionCallResponse";
            case 'v':
                return "NegotiateProtocolVersion";
            case 'n':
                return "NoData";
            case 'N':
                return "NoticeResponse";
            case 'A':
                return "NotificationResponse";
            case 't':
                return "ParameterDescription";
            case 'S':
                return "ParameterStatus";
            case '1':
                return "ParseComplete";
            case 's':
                return "PortalSuspended";
            case 'Z':
                return "ReadyForQuery";
            case 'T':
                return "RowDescription";
            default:
                break;
        }
        const auto            byte  = static_cast<unsigned char>(tag);
        static constexpr char hex[] = "0123456789abcdef";
        return std::string{"message of unknown type 0x"} + hex[byte >> 4] + hex[byte & 0xF];
    }

    /// A message a start-up does not admit where it stands (startup_admits_()): a protocol violation that fails this
    /// attempt, naming the type -- a reconnection run's next attempt, if one is armed, starts from a new link -- and nothing
    /// of the message is applied (Huly QB-1286).
    QB_NOINLINE QB_COLD void
    fail_startup_on_(char tag) {
        const std::string what = "a " + backend_message_name_(tag)
                                 + (_session_live ? " between AuthenticationOk and the first ReadyForQuery" : " before AuthenticationOk")
                                 + ": a protocol violation";
        QB_LOG_CRIT("[pgsql] " << what);
        fail_startup_(error::connection_error{what});
    }

    /// A message the protocol does not allow at that point of a start-up: this attempt fails, and a reconnection run's
    /// policy decides -- nothing of this connection's credentials was decided against it (Huly QB-1286). The cause is named
    /// here: the link is dropped once the attempt has heard, and the server may have closed it by then (Huly QB-1444).
    void
    fail_startup_(error::db_error const &why) {
        name_cause_(qb::io::down_reason::protocol);
        own_error_(copy_error(why));
        if (_session_live) { // the session of AuthenticationOk ends with the link: its loss keeps this word, as a FATAL's
            _server_failed = true;
            _server_error  = copy_error(_error);
        }
        _startup->settle(startup_outcome::failed);
    }

    /// The server or the client's own check refused the startup: terminal for the attempt and for any run.
    void
    refuse_startup_(error::db_error const &why) {
        _refusal = copy_error(why);
        own_error_(copy_error(why));
        if (_startup)
            _startup->settle(startup_outcome::refused);
    }

    /// Whether the attempt under way has failed already, its coroutine queued to say so: what failed it named the cause,
    /// which is the attempt's answer whatever comes due before that coroutine runs (Huly QB-1446).
    [[nodiscard]] bool
    attempt_failed_() const noexcept {
        return (_startup && (_startup->outcome == startup_outcome::failed || _startup->outcome == startup_outcome::refused))
               || (_replay && _replay->error);
    }

    /// Whether the handshake `id` is the one writing on the link now.
    [[nodiscard]] bool
    handshake_live_(std::uint64_t id) const noexcept {
        return id != 0 && _gate->live == id && _link_open;
    }

    /// Names why the open link is about to end, before anything of the user runs. disconnect() fails the query in
    /// flight and what was queued while the link is still open, and drops it after: a loss that falls under one of
    /// those failure callbacks -- it runs the loop, the peer closes -- is the client's end too. Named at the drop
    /// alone, it was read as the peer's: on_disconnected(peer), `down_reason()` `peer`, and, a policy being armed, a
    /// reconnection run after a disconnect() (Huly QB-1283).
    void
    name_cause_(qb::io::down_reason cause) noexcept {
        if (!_link_open)
            return;
        _loss_cause = cause;
        _drop_cause = cause;
        _cause_set  = true;
    }

    /// Tear the link down now, naming the cause; on(disconnected) runs before this returns, or right after
    /// the message handler that called it.
    void
    drop_link_(qb::io::down_reason cause) noexcept {
        if (!_link_open)
            return;
        _loss_cause  = cause;
        _drop_cause  = cause;
        _cause_set   = true;
        _link_open   = false;
        _link_ending = true; // owed from here when the link's own dispatch is on the stack; over at on(event::dispose&&)
        this->disconnect_now();
    }

#ifndef QB_HAS_SSL
    /**
     * @brief Refuse a server-selected authentication method this build cannot perform.
     *
     * MD5 and SCRAM-SHA-256 both need real cryptography (MD5 / PBKDF2-HMAC-SHA256 /
     * HMAC / CSPRNG nonce), which only OpenSSL provides. A `QB_WITH_SSL=OFF` build has
     * none of it, so those code paths are not compiled at all — but the *server* picks
     * the method, so the mismatch is only knowable at runtime, on receipt of the
     * Authentication message. Fail here, loudly and specifically, rather than sending a
     * bogus or empty password and letting the server report a generic auth failure.
     *
     * Uses the same terminal-failure shape as the SCRAM MITM refusal above (QB_LOG_CRIT +
     * flags + resume): this runs inside the protocol message handler on the event-loop
     * thread, so an escaping exception would tear down the loop rather than the
     * connection.
     *
     * @param method Human-readable name of the method the server asked for.
     */
    void
    refuse_auth_without_ssl(const char *method) {
        QB_LOG_CRIT("[pgsql] Server requested " << method
                                                << " authentication, which this build cannot perform: qb was built without OpenSSL "
                                                   "(QB_HAS_SSL undefined / QB_WITH_SSL=OFF). Rebuild qb with OpenSSL, or configure the "
                                                   "PostgreSQL role for 'trust' or 'password' (cleartext) authentication.");
        // Retrying cannot heal a build without OpenSSL: a refusal, terminal (Huly QB-111).
        refuse_startup_(error::connection_error{
            std::string("the server requested ") + method + " authentication, which this build cannot perform (qb built without OpenSSL)"
        });
    }
#endif // !QB_HAS_SSL

#ifdef QB_HAS_SSL
    /**
     * @brief The value-semantic client TLS context the connection options describe -- built the
     *        same way for the session and for an out-of-band `cancel_async()` (Huly QB-113):
     *          default          -> Context::client() (TLS 1.2+, system trust store, verify chain + host);
     *          ssl_verify=none  -> verification off (encrypt only);
     *          ssl_root_cert    -> trust a private CA IN ADDITION to the system store (libpq sslrootcert);
     *          ssl_cert+ssl_key -> present a client certificate (mutual TLS; libpq sslcert/sslkey).
     *        A bad CA/cert/key path leaves `ok()` false: callers fail CLOSED on it.
     */
    [[nodiscard]] qb::io::ssl::Context
    make_client_tls_context() const {
        auto tls = qb::io::ssl::Context::client();
        if (conn_opts_.ssl_verify != qb::pg::ssl_verify_mode::full)
            tls.verify(qb::io::ssl::VerifyMode::none);
        if (!conn_opts_.ssl_root_cert.empty())
            tls.trust(conn_opts_.ssl_root_cert);
        if (!conn_opts_.ssl_cert.empty() && !conn_opts_.ssl_key.empty())
            tls.identity(conn_opts_.ssl_cert, conn_opts_.ssl_key);
        return tls;
    }
#endif // QB_HAS_SSL

    /**
     * @brief The 16-byte PostgreSQL CancelRequest for this session's backend, all big-endian:
     *        int32 length = 16, int32 request code = 80877102 (0x04D2162E), int32 backend process
     *        id, int32 backend secret key -- the two captured from BackendKeyData at connect.
     */
    [[nodiscard]] std::array<std::uint8_t, 16>
    cancel_request_packet() const noexcept {
        std::array<std::uint8_t, 16> pkt{};
        const std::uint32_t          len  = htonl(16u);
        const std::uint32_t          code = htonl(80877102u);
        const std::uint32_t          pid  = htonl(static_cast<std::uint32_t>(serverPid_));
        const std::uint32_t          key  = htonl(static_cast<std::uint32_t>(serverSecret_));
        std::memcpy(pkt.data() + 0, &len, 4);
        std::memcpy(pkt.data() + 4, &code, 4);
        std::memcpy(pkt.data() + 8, &pid, 4);
        std::memcpy(pkt.data() + 12, &key, 4);
        return pkt;
    }

    /**
     * @brief The connect budget of an out-of-band cancel: `connect_timeout` (10 s when unset),
     *        capped at 2 s. The cancel targets the SAME already-reachable endpoint as the live
     *        session, so the connect is normally sub-millisecond; the cap only bounds the
     *        pathological unreachable case -- the whole loop for `cancel()`, one coroutine for
     *        `cancel_async()`.
     */
    [[nodiscard]] qb::duration
    cancel_connect_budget() const noexcept {
        const qb::duration cfg = conn_opts_.connect_timeout > qb::duration::zero()
                                     ? conn_opts_.connect_timeout
                                     : std::chrono::duration_cast<qb::duration>(std::chrono::seconds(10));
        return std::min(cfg, std::chrono::duration_cast<qb::duration>(std::chrono::seconds(2)));
    }

    /// The deadline of one attempt: the policy's, else the `connect_timeout` of the options it runs under -- `given`, those
    /// its call carries and its admission installs; none: the connection's --, else 10 s.
    [[nodiscard]] qb::duration
    attempt_timeout_(qb::duration policy_timeout, connection_options const *given = nullptr) const noexcept {
        if (policy_timeout > qb::duration::zero())
            return policy_timeout;
        auto const &options = given != nullptr ? *given : conn_opts_;
        if (options.connect_timeout > qb::duration::zero())
            return options.connect_timeout;
        return std::chrono::duration_cast<qb::duration>(std::chrono::seconds(10));
    }

    /// Where the one deadline of an attempt falls: `limit` after it `began` -- an instant never reached for a limit the
    /// clock cannot hold. Every step of the attempt -- the transport, the wait for the last link's end, the handshake --
    /// is bounded by this instant: none starts a clock of its own (Huly QB-1284).
    [[nodiscard]] static qb::mono_time
    attempt_deadline_(qb::mono_time began, qb::duration limit) noexcept {
        return limit < qb::mono_time::max() - began ? began + std::chrono::duration_cast<qb::mono_time::duration>(limit) : qb::mono_time::max();
    }

    /// What is left of an attempt before `until`; zero or less: its deadline has fallen. Asked before each step that is
    /// given a duration: qb-io's connector reads one that is not positive as no deadline, and a timer armed with one runs
    /// at once, inside the call that arms it.
    [[nodiscard]] static qb::duration
    left_until_(qb::mono_time until) noexcept {
        return std::chrono::duration_cast<qb::duration>(until - qb::mono_now());
    }

    /**
     * @brief Awaits one transport connect -- TCP, and for a secure database the SSLRequest and the TLS
     *        handshake -- and hands the socket back, open or not. The socket is the frame's: a frame
     *        destroyed first closes it, and a callback that fires after the frame is gone does nothing.
     */
    struct transport_awaiter {
        using transport_sock = std::remove_cvref_t<typename QB_IO_::transport_io_type>;

        Database                     &db;
        qb::duration                  timeout;
        liveness                      alive; // the connection's liveness: it may be finished when this wait ends
        std::optional<transport_sock> sock{};
        std::coroutine_handle<>       handle{};
        std::shared_ptr<bool>         valid{std::make_shared<bool>(true)};
        bool                          failed_now = false; ///< nothing was started (a TLS context that cannot be built)

        transport_awaiter(Database &d, qb::duration t, liveness a)
            : db(d)
            , timeout(t)
            , alive(std::move(a)) {}
        transport_awaiter(transport_awaiter const &)            = delete;
        transport_awaiter &operator=(transport_awaiter const &) = delete;
        ~transport_awaiter() {
            *valid = false;
            leave_(); // destroyed while it waits: nothing of this frame stays behind
        }

        [[nodiscard]] bool
        await_ready() const noexcept {
            return false;
        }

        bool
        await_suspend(std::coroutine_handle<> h) {
            qb::io::async::track_suspension(h, "pgsql connect");
            handle  = h;
            auto cb = [this, v = valid](transport_sock &&s) {
                if (!*v)
                    return; // the frame is gone; the socket closes with s
                sock.emplace(std::move(s));
                qb::io::async::resume_via_current(handle);
            };
            const qb::io::uri connect_uri = db.server_uri_();
            if constexpr (transport_sock::is_secure()) {
#ifdef QB_HAS_SSL
                // PostgreSQL negotiates TLS in-band (the cleartext SSLRequest packet) BEFORE
                // the handshake. Drive the whole connect → SSLRequest → TLS handshake through
                // the connector's STARTTLS path so it runs fully asynchronously on the event
                // loop (no blocking send/recv/handshake). A server that declines SSL fails the
                // connect — a secure database requires TLS; use the plain tcp::database for
                // cleartext.
                // ssl_verify_mode::full -> verify the chain + host (the connector passes the remote host to
                // ssl::socket::init_client); ::none -> encrypt only. The socket's ssl::Context (built below)
                // governs verification, so the STARTTLS connector is handed a ready socket, not a verify bool.
                const bool verify = (db.conn_opts_.ssl_verify == qb::pg::ssl_verify_mode::full);
                if (!verify) {
                    // P2: encrypt-only (ssl_verify=none, the documented libpq-matching default) does NOT
                    // check the server certificate chain or hostname, leaving an active-MITM window on an
                    // untrusted network. SCRAM-SHA-256 mutual auth (enforced since the P1 fix) still
                    // authenticates the server, but non-SCRAM auth and the TLS channel itself are
                    // unprotected. Surface it ONCE so an unverified secure connection is never silent.
                    static std::atomic<bool> warned_unverified_tls{false};
                    if (!warned_unverified_tls.exchange(true, std::memory_order_relaxed)) {
                        QB_LOG_WARN("[pgsql] TLS WITHOUT certificate verification (ssl_verify=none): the server "
                                    "certificate chain/hostname is NOT verified. Set ssl_verify_mode::full to "
                                    "authenticate the server (or rely on SCRAM-SHA-256 mutual auth).");
                    }
                }
                auto tls = db.make_client_tls_context();
                if (!tls.ok()) {
                    // Fail CLOSED on a bad CA/cert/key path rather than silently connecting without it.
                    db.own_error_(error::connection_error{"pgsql: TLS context configuration failed: " + tls.error()});
                    failed_now = true;
                    return false;
                }
                transport_sock s{std::move(tls)};
                qb::io::async::tcp::starttls_connect<transport_sock, postgres_ssl_negotiator>(std::move(s), connect_uri, std::move(cb),
                                                                                              timeout);
#else
                db.own_error_(error::connection_error{"ssl transport requires QB_HAS_SSL"});
                failed_now = true;
                return false;
#endif
            } else {
                qb::io::async::tcp::connect<transport_sock>(connect_uri, std::move(cb), timeout);
            }
            db._transport = this; // let go by what supersedes the attempt (release_waits_())
            return true;
        }

        transport_sock
        await_resume() {
            leave_(); // the wait is over: the attempt's later waits are not this one, which lives as long as the attempt
            return sock ? std::move(*sock) : transport_sock{};
        }

        /// Takes this wait back from the connection, when there is still one to take it from.
        void
        leave_() noexcept {
            if (alive.alive() && db._transport == this)
                db._transport = nullptr;
        }

        /// Ends the wait with no transport: what superseded the attempt owns the connection, and the attempt reads
        /// so at the scheduler's next drain -- once, a frame the connector has already queued is not queued again.
        /// The connector goes on by itself; its report finds `valid` false, and its socket closes with it. A
        /// disconnect() made while the transport was being made answered the awaiting connect() only then: at
        /// `connect_timeout` when the peer says nothing (Huly QB-1283).
        void
        let_go() noexcept {
            qb::io::async::schedule_via_current(handle);
        }
    };
    transport_awaiter *_transport = nullptr; ///< the transport wait the attempt is in, if any

    /// What the hook's runner leaves for the handshake that waits for it.
    struct hook_state : qb::io::async::with_timeout<hook_state> {
        hook_state()
            : qb::io::async::with_timeout<hook_state>(qb::duration::zero()) {}

        // The runner owns this timer while it waits. Cancellation can destroy both (Huly QB-1284).
        void
        on(auto const &) noexcept {
            end_hook_(*this);
        }

        bool                    done    = false;
        bool                    verdict = false;
        std::string             why; ///< what the hook threw
        std::coroutine_handle<> waiter{};
        std::coroutine_handle<> runner{}; ///< the runner's frame while there is one: emptied by that frame as it goes
    };

    /// The copy of the handshake hook its runner calls: it ends with that runner, started or not, as `held_by_frame` says.
    class held_hook {
        ended_callables *_ended;
        liveness         _alive;
        handshake_hook   _hook;

    public:
        held_hook(ended_callables &ended, liveness alive, handshake_hook const &hook)
            : _ended(&ended)
            , _alive(std::move(alive))
            , _hook(hook) {}
        held_hook(held_hook &&from) noexcept
            : _ended(from._ended)
            , _alive(from._alive) {
            _hook.swap(from._hook);
        }
        held_hook &operator=(held_hook &&) = delete;
        ~held_hook() {
            const held_by_frame<handshake_hook> end{*_ended, std::move(_alive), _hook};
        }

        [[nodiscard]] qb::io::async::task<bool>
        operator()(handshake_session &session) const {
            return _hook(session);
        }
    };

    /**
     * @brief Runs the handshake hook to its end in a frame of its own, so that what ends the attempt can CANCEL it.
     * @details The handshake awaited the hook itself, and nothing but the hook's return ended that wait: a hook that
     *          waits on anything but its own session -- a timer, another connection, an actor's answer -- outlived the
     *          attempt's deadline (which drops the link and resumes nobody), a `disconnect()` and the connection's
     *          destruction; `connect()` was unanswered and `state()` read `handshaking` on a link long gone until it
     *          returned. The hook runs here, spawned; the handshake waits in `hook_awaiter`, which the hook's end or
     *          what ends the attempt lets go; and the hook BELONGS to that wait: one that has not ended when the
     *          handshake's frame goes on, or is destroyed, is cancelled -- this frame destroyed where it waits
     *          (`end_hook_()`). Whatever it had begun elsewhere is its own to undo, by the destructors of what its
     *          frame holds. A runner that first runs after its handshake was let go, or destroyed, never starts the
     *          hook. The state is held as qb-io's helpers hold theirs (`spawned_state`): this frame empties its slot
     *          as it goes, whoever destroys it, so nobody keeps the handle of a frame that is gone. Not
     *          `make_cancellable()`, `when_any()` nor `with_deadline()`: each destroys the losing frame from the
     *          scheduler's drain, at once -- before a hook that awaits a query of its own session has read that
     *          query's failure, and under the body of a hook that is executing (Huly QB-1283).
     */
    static qb::io::async::task<void>
    run_hook_(held_hook hook, handshake_session session, qb::io::async::detail::spawned_state<hook_state> state) {
        if (!state->waiter)
            co_return; // what ended the attempt came first, or the handshake's frame is gone: the hook never starts
        try {
            const bool verdict = co_await hook(session); // into a local: g++ 14 does not type it inside another expression here
            state->verdict     = verdict;
        } catch (std::exception const &ex) {
            try {
                state->why = ex.what();
            } catch (std::bad_alloc const &) { // no words: a refusal all the same
            }
        } catch (...) {
            state->why = "unknown";
        }
        state->done = true;
        if (const auto waiter = std::exchange(state->waiter, {}))
            qb::io::async::schedule_via_current(waiter);
    }

    /**
     * @brief Ends a hook that has not ended: its runner -- and the hook's frame with it, where it waits -- is destroyed
     *        once no coroutine of this thread is executing.
     * @details Called when the handshake's wait ends: its frame goes on, or is destroyed. Destroying a frame that is
     *          EXECUTING is undefined, and the hook may be: qb-core resumes a coroutine inline where its `ask` reply is
     *          routed, and a hook resumed so that runs the loop from its body has its handshake resumed under it.
     *          qb-io's own test says whether a coroutine of the thread is executing -- a drain on the stack, or such
     *          an inline resume. While one is, the cancel waits: it is tried again from the loop, a millisecond
     *          later. So a hook let go by what ended its attempt is destroyed from the loop, after what was already
     *          queued has run -- one that was already made ready runs to where it next waits --, and a hook whose
     *          run is destroyed from outside any coroutine goes at once. The runner holds its own retry timer (Huly QB-1284). The
     *          test answers for this thread's scheduler alone: a hook resumed by ANOTHER scheduler's drain that runs
     *          the loop from its body is not seen executing -- qb-io has no thread-wide answer --, and is destroyed
     *          under its own body; keep a hook's frames on the thread's scheduler (Huly QB-1283).
     */
    static void
    end_hook_(hook_state &state) noexcept {
        if (state.done || !state.runner)
            return;
        auto *const scheduler = qb::io::async::detail::cleanup_scheduler();
        if (scheduler != nullptr && qb::io::async::detail::resuming_one_of_its_own(*scheduler)) {
            state.setTimeout(std::chrono::milliseconds{1});
            return;
        }
        qb::io::async::detail::cleanup_cancel_spawned(std::exchange(state.runner, {}));
    }

    /// The handshake's wait for its hook: let go by the hook's end (run_hook_()) or by what ends the attempt -- the
    /// loss of its link (the deadline and a disconnect() drop it), the connection's destruction --, once: whoever
    /// comes first takes the waiter. The hook is this wait's: when it ends, a hook that has not is ended with it.
    struct hook_awaiter {
        Database                   &db;
        liveness                    alive;
        std::shared_ptr<hook_state> state;

        hook_awaiter(Database &d, liveness a, std::shared_ptr<hook_state> s)
            : db(d)
            , alive(std::move(a))
            , state(std::move(s)) {}
        hook_awaiter(hook_awaiter const &)            = delete;
        hook_awaiter &operator=(hook_awaiter const &) = delete;
        ~hook_awaiter() {
            state->waiter = {}; // a frame destroyed while it waits is never resumed
            leave_();
            end_hook_(*state);
        }

        [[nodiscard]] bool
        await_ready() const noexcept {
            return state->done;
        }

        bool
        await_suspend(std::coroutine_handle<> h) {
            qb::io::async::track_suspension(h, "pgsql handshake hook");
            state->waiter = h;
            db._hook      = this;
            return true;
        }

        void
        await_resume() noexcept {
            leave_();
        }

        void
        leave_() noexcept {
            if (alive.alive() && db._hook == this)
                db._hook = nullptr;
        }

        void
        let_go() noexcept {
            if (const auto waiter = std::exchange(state->waiter, {}))
                qb::io::async::schedule_via_current(waiter);
        }
    };
    hook_awaiter *_hook = nullptr; ///< the handshake's wait for its hook, if any

    /**
     * @brief Install an opened socket as the connection's link and start the PostgreSQL session on it.
     *
     * Every connect path funnels through here -- a plain `connect()`, `connect_with_retry()` and each
     * attempt of a reconnection run -- so this is where the previous session's state goes:
     * - the bytes and the protocol of the previous link (a bare reconnect sent the bytes of the queries
     *   `disconnect()` failed ahead of the StartupMessage, Huly QB-202);
     * - the per-backend state: the prepared statements and the protocol `Close` messages still owed to
     *   them, the ParameterStatus cache, the transaction status and the cancel key (a bare reconnect kept
     *   the statement cache, and an `execute(name)` of the old backend's statement failed on the server
     *   with 26000 instead of being refused client-side, Huly QB-1095);
     * - the authentication exchange, replaced by a fresh one (`auth_exchange`): nothing an earlier link's
     *   exchange kept -- its state, its keys, its nonce, its gs2 header -- is read on this one.
     * Then the StartupMessage leaves, the connection is `handshaking`, and what is left of the attempt's deadline
     * covers the whole handshake -- authentication, the user's hook and the LISTEN replay.
     *
     * @param sock The connected transport (a secure one has run its SSLRequest and TLS handshake).
     * @param limit The attempt's deadline, from its beginning: what the log says.
     * @param left What is left of it, positive: when the link is dropped if the connection is not ready.
     */
    template <typename Sock_>
    void
    install_link_(Sock_ &&sock, qb::duration limit, qb::duration left) {
        auto startup = std::make_shared<startup_slot>(); // first: refused, nothing of an earlier link was touched
        this->reset_for_reconnect();
        storage_.clear();
        server_params_.clear();
        _settings = {};
        // No status, no mark of a failed block and no block's record of an earlier session: its end cleared them
        // (note_session_end_()), and a link starts from none all the same, as through 3.3.0 (Huly QB-1283).
        ++_block_ends;
        _txn_status      = 'I';
        _last_txn_failed = false;
        let_go_block_();
        _owed             = owed_word::none;
        serverPid_        = 0;
        serverSecret_     = 0;
        this->transport() = std::forward<Sock_>(sock);
        try {
            this->template switch_protocol<pg_protocol>(*this);
            this->start();
        } catch (...) {
            this->transport().close(); // no link was made of it, and none is to be dropped: the server is not left with one
            throw;
        }
        _auth                  = auth_exchange{}; // a fresh exchange: nothing of an earlier link's authentication is kept
        _error                 = copy_error(no_error());
        _error_stale           = false; // from this link on, error() is this attempt's
        _current_command       = root_transaction();
        _current_query         = nullptr;
        _replan                = replan_phase::none;
        _query_sent            = false;
        _ready_for_query       = false;
        _raw_listen_seen       = false;
        _link_open             = true;
        _cause_set             = false;
        _server_failed         = false;
        _server_error          = copy_error(no_error());
        _session_ready         = false;
        _session_live          = false;
        _state                 = qb::io::connection_state::handshaking;
        const std::uint64_t id = ++_handshake_seq;
        _gate->live            = id;
        _startup               = std::move(startup);
        _replay.reset();
        _held_notifications.clear(); // a session that never became ready has no notifications to give
        // error() was reset above: the connection's own word. The kept cause stays: this install keeps the result, false
        // while a loss is still owed, and the cause lives as long as that result (hook_keep_found_cause()). And this link
        // belongs to the lifecycle that installs it.
        _error_kept->reset();
        _link_lifecycle = _lifecycle;
        send_startup_message();
        // Owned, cancellable deadline (see connect_deadline_timer_): reassigning here cancels the previous one, and ~Database this
        // one -- never fired into a freed `this`. A handshake it finds running is a transport failure: a run may try again.
        // Armed with what the attempt has left, not with its limit again: the deadline is the attempt's (Huly QB-1284).
        connect_deadline_timer_ = qb::io::async::scoped_callback(std::function<void()>([this, id, limit]() {
                                                                     (void) limit; // read by the log line alone
                                                                     if (!handshake_live_(id) || attempt_failed_())
                                                                         return;
                                                                     const ended_callables::frame under{_ended};
                                                                     QB_LOG_WARN("[pgsql] the connection was not ready within "
                                                                                 << qb::detail::to_ev_seconds(limit)
                                                                                 << "s of its attempt's beginning; dropping the link");
                                                                     drop_link_(qb::io::down_reason::peer);
                                                                     if (!_server_failed) // a FATAL under the hook keeps its word
                                                                         own_error_(thrown_error("connection timeout"));
                                                                 }),
                                                                 left);
    }

    /**
     * @brief The new session's part of the handshake that cannot wait for a coroutine: run at
     *        AuthenticationOk, before the first ReadyForQuery can dispatch anything (Huly QB-111).
     * @details The listened set is replayed: one simple query of `LISTEN` statements, queued first, so it
     *          leaves before the hook's queries. The NOTIFYs it lets through before the session is ready
     *          are held, and released at `ready` behind the gap marker (`enter_ready_()`).
     */
    void
    begin_session_() {
        if (_listened.empty())
            return;
        std::string sql;
        for (auto const &channel : _listened) {
            sql += build_listen_sql(channel);
            sql += ';';
        }
        auto slot = std::make_shared<replay_slot>();
        _replay   = slot;
        const ended_callables::frame under{_ended}; // the push is the library's own
        admit_([&] {
            this->execute(std::string_view(sql), own_callable{[this, slot](Transaction &, resultset) {
                              _raw_listen_seen = false; // the replay's LISTENs are not raw SQL
                              slot->settle(std::nullopt);
                          }},
                          own_callable{[this, slot](error::db_error const &e) {
                              _raw_listen_seen = false;
                              slot->settle(copy_error(e));
                          }});
        });
    }

    /// Queue a query of the handshake while the connection is not ready.
    template <typename Fn>
    void
    admit_(Fn &&fn) {
        _gate->admitting = true;
        auto admitted    = qb::scope_guard([this] { _gate->admitting = false; });
        std::forward<Fn>(fn)();
    }

    /// The handshake succeeded: the connection is usable, then the user is told.
    void
    enter_ready_() {
        const bool follows_gap = _ever_ready; // an earlier ready session of this lifecycle: the server published meanwhile
        if (follows_gap)
            ++_stats.reconnects; // a ready connection reached after a lost one
        ++_ready_times;          // a session begins (hook_sessions_begun())
        _state         = qb::io::connection_state::ready;
        _session_ready = true;
        _result        = true; // the session begins here: a drain's, a handshake's failure is not its (QB-1283)
        _error         = copy_error(no_error());
        _recovering    = false;
        _ever_ready    = true;
        _gate->live    = 0;
        _error_kept->reset(); // nor a word kept beside error(): the session begins with none
        _found_cause.reset();
        _startup.reset();
        _replay.reset();
        connect_deadline_timer_.reset();
        // In this order, as qbm-redis releases a ready connection: the hole first, then what the new
        // session received while it was handshaking, then the user is told. Whoever learns of the gap can
        // query at once -- the connection is ready. A callback that disconnects or connects again (the
        // epoch moves) stops the release: what is left belonged to a session that is over.
        const auto epoch = _epoch;
        if (follows_gap) {
            tell_consumer_([](auto &consumer) { consumer.on_pg_notify_gap(::qb::io::gap_info{::qb::io::gap_reason::reconnect, 0}); }, "gap");
            if (epoch != _epoch || _state != qb::io::connection_state::ready)
                return;
        }
        while (!_held_notifications.empty()) {
            auto n = std::move(_held_notifications.front());
            _held_notifications.pop_front();
            try { // as under the read dispatch: what a handler throws is not the session's
                deliver_notification_(std::move(n));
            } catch (std::exception const &ex) {
                QB_LOG_WARN("[pgsql] the handler of a held NOTIFY threw: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[pgsql] the handler of a held NOTIFY threw a non-std exception");
            }
            if (epoch != _epoch || _state != qb::io::connection_state::ready)
                return;
        }
        tell_(_on_connected, "on_connected");
    }

    /// Whether `err` is what install_link_() reset error() to: the attempt has no error of its own yet (Huly QB-1283).
    [[nodiscard]] static bool
    no_error_of_its_own_(error::db_error const &err) noexcept {
        return err.server_fields() == nullptr && err.code.empty() && std::string_view{err.what()} == no_error_yet;
    }

    /// The connection's word for a session the client ends: "by client" -- or the server's error, when that had ended
    /// the session first. Said BEFORE anything of the user runs: what a failure callback pushes or throws after it is
    /// put back (restore_error_()), and what its connect() or disconnect() makes the connection say stands (QB-1283).
    void
    say_client_end_() {
        own_error_(_server_failed ? copy_error(_server_error) : error::db_error{end_words::get().by_client});
    }

    /// The error of a run that spent its policy: its words, then the last attempt's error after them -- its SQLSTATE
    /// when the server sent it. Every attempt that ends leaves an error of its own (a link it never had, a loss, the
    /// server's, the deadline's), so the words stand alone only for a run that made none: a policy of zero attempts.
    /// The reconnection run of such a policy carries why the session it follows ended, named as that -- no attempt was
    /// made (Huly QB-1283).
    [[nodiscard]] static error::connection_error
    exhausted_(error::db_error const &last, int attempts, bool after_loss) {
        std::string what{"reconnection attempts exhausted"};
        if (attempts > 0)
            what += " -- the last attempt: ";
        else if (after_loss && !no_error_of_its_own_(last))
            what += " -- the policy allows none; the session ended with: ";
        else
            return error::connection_error{what};
        what += last.what();
        if (last.server_fields() != nullptr)
            what += " (SQLSTATE " + last.code + ")";
        return error::connection_error{what};
    }

    /// Terminal: a consumer's stream drains then ends, the user is told. Supersedes the current owner. `attempts`: what
    /// a run that spent its policy made (retries_exhausted); `after_loss`: that run is the reconnection run of a lost
    /// ready session.
    void
    enter_down_(qb::io::down_reason reason, int attempts = 0, bool after_loss = false) {
        restore_error_(); // the run's words are made of the owner's last word
        _state       = qb::io::connection_state::down;
        _down_reason = reason;
        _recovering  = false;
        _held_notifications.clear();
        if (reason == qb::io::down_reason::handshake_refused)
            own_error_(std::move(_refusal));
        else if (reason == qb::io::down_reason::retries_exhausted) {
            try {
                own_error_(exhausted_(_error, attempts, after_loss));
            } catch (std::bad_alloc const &) { // the last attempt's own error stays
            }
        }
        const auto epoch = ++_epoch;
        settle_down_(reason, epoch);
    }

    void
    settle_down_(qb::io::down_reason reason, std::uint64_t epoch) {
        tell_consumer_([](auto &consumer) { consumer.on_pg_notify_down(); }, "end");
        if (epoch != _epoch)
            return; // a callback connected again: the client did not stay down
        tell_(_on_down, "on_down", reason);
    }

    /// Called from a catch: what was thrown, memory refused as a rule, is the connection's error.
    void
    name_what_was_thrown_() noexcept {
        try {
            throw;
        } catch (std::exception const &thrown) {
            own_error_(thrown_error(thrown.what()));
        } catch (...) {
            own_error_(thrown_error("unknown exception"));
        }
    }

    /// Called from a catch: an attempt something was refused to -- memory -- is one that failed. Its link goes, and another
    /// attempt may follow (Huly QB-1284).
    [[nodiscard]] attempt_outcome
    attempt_threw_(liveness const &alive, std::uint64_t const epoch) noexcept {
        if (alive.finished() || epoch != _epoch)
            return attempt_outcome::cancelled;
        const bool ended_by_server = _link_open && _server_failed;
        _loss_cause                = qb::io::down_reason::peer;
        static_cast<void>(finish_attempt_(attempt_outcome::transport_failed));
        if (alive.finished() || epoch != _epoch)
            return attempt_outcome::cancelled;
        if (!ended_by_server) // said last, as the deadline's word is: the loss of the link is not why it ended
            name_what_was_thrown_();
        return attempt_outcome::transport_failed;
    }

    /// Called from a catch: a run something was refused to between two attempts, or before the first, has none left. The
    /// connection goes down, and says so to whoever it owes it (Huly QB-1284).
    void
    end_run_(run_mode const mode, liveness const &alive, std::uint64_t const epoch) noexcept {
        if (alive.finished() || epoch != _epoch)
            return;
        _error_stale = false;
        name_what_was_thrown_();
        if (mode == run_mode::single)
            enter_down_(qb::io::down_reason::peer);
        else
            enter_down_(qb::io::down_reason::retries_exhausted, 1, mode == run_mode::recovery);
    }

    /// The reconnection run: the policy's attempts, until ready, refused, spent or superseded.
    qb::io::async::task<void>
    run_(RetryPolicy policy, liveness alive, std::uint64_t epoch) {
        // A task first runs at the scheduler's next drain, not at spawn(): the client may be gone by then.
        if (alive.finished() || epoch != _epoch)
            co_return;
        QB_LOG_INFO("[pgsql] auto-reconnect starting");
        bool ok = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::recovery, alive, epoch, qb::mono_now());
        } catch (...) {
            end_run_(run_mode::recovery, alive, epoch);
        }
        if (alive.finished())
            co_return;
        if (ok)
            QB_LOG_INFO("[pgsql] auto-reconnect succeeded");
        else
            QB_LOG_WARN("[pgsql] auto-reconnect failed");
    }

    /**
     * @brief The one engine behind every connect form and the reconnection run: attempts until the
     *        connection is ready, the handshake is refused, the policy is spent, or the lifecycle is
     *        superseded.
     * @param policy The attempts and their backoff (one attempt for a plain connect()).
     * @param mode A plain connect() (its failure is the link's cause), an explicit run
     *             (connect_with_retry), or the reconnection run (`reconnecting` between attempts).
     * @param began When the first attempt was accepted: its clock starts there, each later attempt's when it begins,
     *              after the back-off. One clock an attempt, `limit` long (Huly QB-1284).
     */
    qb::io::async::task<bool>
    establish_(RetryPolicy policy, run_mode mode, liveness alive, std::uint64_t epoch, qb::mono_time began) {
        static thread_local std::mt19937 rng{std::random_device{}()};
        const auto         between = mode == run_mode::recovery ? qb::io::connection_state::reconnecting : qb::io::connection_state::connecting;
        const qb::duration limit   = attempt_timeout_(policy.connect_timeout);
        int                attempt = 0;
        const held_by_frame<decltype(policy.on_retry)> on_retry{_ended, alive, policy.on_retry};
        while (policy.allows_attempt(attempt)) {
            if (alive.finished() || epoch != _epoch)
                co_return false;
            if (++attempt != 1)
                began = qb::mono_now();
            _state       = between;
            auto outcome = attempt_outcome::cancelled;
            try {
                outcome = co_await attempt_(limit, attempt_deadline_(began, limit), alive, epoch);
            } catch (...) {
                outcome = attempt_threw_(alive, epoch);
            }
            if (alive.finished() || epoch != _epoch || outcome == attempt_outcome::cancelled)
                co_return false; // disconnect(), a new connect() or destruction owns the state now
            // An attempt of this lifecycle ended: error() is its own from here, a link installed or not.
            _error_stale = false;
            if (outcome == attempt_outcome::ready)
                co_return true;
            if (outcome == attempt_outcome::refused) { // a verdict of authentication, from one of its parties (Huly QB-1286)
                enter_down_(qb::io::down_reason::handshake_refused);
                co_return false;
            }
            _state = between; // the attempt's link is gone: the run waits, or ends
            if (!policy.allows_attempt(attempt))
                break;
            const qb::duration wait = policy.next_delay(attempt, &rng);
            tell_(policy.on_retry, "on_retry", attempt, wait);
            if (alive.finished() || epoch != _epoch)
                co_return false; // on_retry disconnected
            // The back-off: let go by what supersedes the run -- disconnect(), the connection's destruction.
            co_await backoff_awaiter{*this, alive, wait};
        }
        if (alive.finished() || epoch != _epoch)
            co_return false;
        enter_down_(mode == run_mode::single ? _loss_cause : qb::io::down_reason::retries_exhausted, attempt, mode == run_mode::recovery);
        co_return false;
    }

    /// One attempt: the transport, then the handshake on the new link.
    /// The texts of the StartupMessage, channel_binding, ssl_verify and require_auth, validated before anything is sent: a
    /// null byte in the user, the database or a startup option (Huly QB-1284), a value libpq does not take, a mixed or
    /// repeated require_auth list, channel_binding=require or ssl_verify=full on a link that is not TLS -- a refusal that
    /// names the option and its value, terminal like the server's (Huly QB-1283). Kept for the handshake when valid.
    [[nodiscard]] std::optional<error::db_error>
    options_refusal_() {
        std::string unsendable = message::null_byte_in(conn_opts_.user, "the user");
        if (unsendable.empty())
            unsendable = message::null_byte_in(conn_opts_.database, "the database");
        for (auto option = client_opts_.begin(); unsendable.empty() && option != client_opts_.end(); ++option) {
            unsendable = message::null_byte_in(option->first, "the name of a startup option");
            if (unsendable.empty())
                unsendable = message::null_byte_in(option->second, "the startup option " + option->first);
        }
        if (!unsendable.empty())
            return error::connection_error{unsendable};
        switch (conn_opts_.channel_binding) {
            case binding_mode::disable:
            case binding_mode::prefer:
            case binding_mode::require:
                _binding = conn_opts_.channel_binding;
                break;
            default: // a value cast into the enumeration
                return error::connection_error{
                    "invalid channel_binding value: " + std::to_string(static_cast<int>(conn_opts_.channel_binding))
                    + " (disable, prefer or require)"
                };
        }
#ifndef QB_HAS_SSL
        if (_binding == binding_mode::require)
            return error::connection_error{
                "channel_binding=require, and this build has no TLS (qb built without OpenSSL): channel binding cannot be met"
            };
#endif
        // ssl_verify: applied on a TLS type, refused where it asks for a verification no link of this type makes -- a
        // cleartext tcp::database, a socket -- as channel_binding=require is: never ignored (Huly QB-1283).
        if (conn_opts_.ssl_verify != qb::pg::ssl_verify_mode::none && conn_opts_.ssl_verify != qb::pg::ssl_verify_mode::full)
            return error::connection_error{
                "invalid ssl_verify value: " + std::to_string(static_cast<int>(conn_opts_.ssl_verify)) + " (none or full)"
            };
        using transport_sock = std::remove_cvref_t<typename QB_IO_::transport_io_type>;
        if constexpr (!transport_sock::is_secure()) {
            if (_binding == binding_mode::require)
                return error::connection_error{"channel_binding=require, and this connection is not TLS: channel binding needs a TLS link"};
            if (conn_opts_.ssl_verify == qb::pg::ssl_verify_mode::full)
                return error::connection_error{
                    "ssl_verify=full, and this connection is not TLS: verifying the server needs a TLS type (tcp::ssl::database)"
                };
        }
        std::string refusal; // the list read by the rules connection_options::parse() applies (Huly QB-1283)
        _auth_accepted = qb::pg::detail::require_auth_methods(conn_opts_.require_auth, refusal);
        if (!refusal.empty())
            return error::connection_error{refusal};
        return std::nullopt;
    }

    /// What require_auth calls a request, for its refusal.
    [[nodiscard]] static char const *
    auth_request_name_(std::uint8_t method) noexcept {
        switch (method) {
            case method_password:
                return "password (cleartext)";
            case method_md5:
                return "md5";
            case method_scram:
                return "scram-sha-256 (SASL)";
            case method_gss:
                return "gss";
            case method_sspi:
                return "sspi";
            case method_oauth:
                return "oauth (SASL OAUTHBEARER)";
            default:
                return "none (no authentication)";
        }
    }

    /// require_auth's refusal of a request it does not allow: the option, its value and what the server asked.
    [[nodiscard]] error::db_error
    not_allowed_(std::uint8_t asked) const {
        return error::connection_error{
            "require_auth=" + conn_opts_.require_auth + ": the server asked for " + auth_request_name_(asked)
            + " authentication, which it does not allow"
        };
    }

    /// The request `auth_state` against channel_binding=require and require_auth, BEFORE it is answered: a refusal that
    /// names the option, its value and what the server asked -- nothing secret has been sent (Huly QB-1283).
    [[nodiscard]] std::optional<error::db_error>
    auth_request_refusal_(integer auth_state) {
        if (auth_state == SCRAM_SHA256_CLIENT_PROOF || auth_state == SCRAM_SHA256_SERVER_CHECK)
            return std::nullopt; // a SASL continuation: accepted only in the state that expects it (answer_authentication_)
        if (auth_state == GSSContinue)
            return std::nullopt; // not implemented: refused as such
        if (auth_state == OK) {
            // require: the session goes on only over a SCRAM-SHA-256-PLUS exchange of THIS link that finished with a
            // binding sent -- not over a server that asked for nothing (this client's check, at this message).
            if (_binding == binding_mode::require && !_auth->bound())
                return error::connection_error{"channel_binding=require: the server authenticated the client without channel binding"};
            if (!_auth->requested && !(_auth_accepted & method_none))
                return error::connection_error{
                    "require_auth=" + conn_opts_.require_auth
                    + ": the server authenticated the client without asking for any method (none), which it "
                      "does not allow"
                };
            return std::nullopt;
        }
        _auth->requested = true;
        if (auth_state == SCRAM_SHA256)
            return std::nullopt; // SASL: its mechanisms say which method it is -- checked where they are read
        const std::uint8_t asked = auth_state == Cleartext     ? method_password
                                   : auth_state == MD5Password ? method_md5
                                   : auth_state == SSPI        ? method_sspi
                                   : auth_state == GSS         ? method_gss
                                                               : 0;
        if (asked == 0)
            return std::nullopt; // a method this client does not implement: refused as such
        if (!(_auth_accepted & asked))
            return not_allowed_(asked);
        if (_binding == binding_mode::require && asked != method_scram)
            return error::connection_error{
                std::string{"channel_binding=require: the server asked for "} + auth_request_name_(asked)
                + " authentication, which binds no channel"
            };
        return std::nullopt;
    }

    /// An attempt whose transport failed: 3.3.0's words, then the reason TLS gave for a handshake that did not complete --
    /// "certificate verify failed: self-signed certificate" --, which the never-open socket carries. None where TLS did not
    /// speak -- a refused port, the deadline, a server that declined it --, nor in a transport that keeps no such record.
    template <typename Socket>
    [[nodiscard]] static QB_NOINLINE QB_COLD auto
    transport_failure_(Socket const &sock) -> error::connection_error {
        std::string told = "connection / TLS handshake failed";
        if constexpr (requires {
                          { sock.tls_failure_message() } -> std::convertible_to<std::string>;
                      }) {
            if (const std::string reason = sock.tls_failure_message(); !reason.empty())
                told.append(": ").append(reason);
        }
        return error::connection_error{told};
    }

    /// One attempt: the transport, the wait for the last link's end, then the handshake on the new link, all before
    /// `until` -- the attempt's one deadline, `limit` after it began. A step is given what the steps before it left; with
    /// nothing left the attempt has failed, by its deadline (Huly QB-1284).
    qb::io::async::task<attempt_outcome>
    attempt_(qb::duration limit, qb::mono_time until, liveness alive, std::uint64_t epoch) {
        if (auto refusal = options_refusal_()) [[unlikely]] {
            QB_LOG_CRIT("[pgsql] " << refusal->what());
            _refusal = *refusal; // nothing is sent: terminal, as the server's refusal (Huly QB-1283)
            co_return attempt_outcome::refused;
        }
        const qb::duration for_transport = left_until_(until);
        if (for_transport <= qb::duration::zero()) [[unlikely]]
            co_return out_of_time_(); // before it ran: nothing was dialled
        transport_awaiter connecting{*this, for_transport, alive};
        auto              sock = co_await connecting;
        if (alive.finished() || epoch != _epoch)
            co_return attempt_outcome::cancelled; // the socket closes with this frame
        if (!sock.is_open()) {
            if (!connecting.failed_now)
                own_error_(transport_failure_(sock));
            _loss_cause = qb::io::down_reason::peer;
            co_return attempt_outcome::transport_failed;
        }
        // Never over a link whose teardown is owed or running, nor under a completion callback of this connection: a
        // caller that ended its link from a query callback and then ran the loop is still on the stack. What this
        // attempt finds when it runs again decides; its deadline bounds the wait (QB-1278, QB-1283) -- the attempt's own,
        // what the transport left of it: once it has fallen the attempt is over, whatever holds the link then.
        link_free_awaiter link_free{*this, until};
        while (!link_installable_()) {
            const bool in_time = co_await link_free;
            if (alive.finished() || epoch != _epoch)
                co_return attempt_outcome::cancelled; // the socket closes with this frame
            if (!in_time) {
                own_error_(link_held_());
                _loss_cause = qb::io::down_reason::peer;
                co_return attempt_outcome::transport_failed; // the socket closes with this frame: no session began on it
            }
        }
        const qb::duration for_handshake = left_until_(until);
        if (for_handshake <= qb::duration::zero()) [[unlikely]]
            co_return out_of_time_(); // the socket closes with this frame: no StartupMessage left on it
        install_link_(std::move(sock), limit, for_handshake);
        co_return co_await handshake_(alive, epoch);
    }

    /// An attempt whose deadline fell before a link could be installed: it failed as one whose handshake ran out of
    /// time does, with the same words, and nothing was sent.
    [[nodiscard]] attempt_outcome
    out_of_time_() {
        own_error_(thrown_error("connection timeout"));
        _loss_cause = qb::io::down_reason::peer;
        return attempt_outcome::transport_failed;
    }

    /**
     * @brief The handshake on a fresh link: the protocol's, the user's hook, the LISTEN replay.
     * @details The protocol's own handshake is message-driven (authentication, ParameterStatus,
     *          BackendKeyData, the first ReadyForQuery); this coroutine waits for its outcome. A server
     *          that refuses the session -- SQLSTATE class 28 (credentials, authorization) or 3D000 (no
     *          such database) -- or a server proof that does not verify is a refusal: terminal. Any other
     *          failure of the startup, a link lost on the way or a deadline is one more attempt. The hook
     *          then runs with a `handshake_session`, and the replay queued at AuthenticationOk is awaited:
     *          a replay the server failed is one more attempt (only class 28 and 3D000 refuse). A FATAL the
     *          server sent meanwhile ended the session (`_server_failed`): it is read at each resumption -- after
     *          the startup (a FATAL in the read that held its ReadyForQuery: no hook runs, no replay is awaited),
     *          after the hook (before its verdict, which decides nothing of a session the server ended) and after
     *          the replay (before its own error) --, and the attempt is over, one more attempt with that FATAL its
     *          error, whichever of the server's close and the resumption the loop delivers first. Every path to
     *          `ready` passes one of the three reads with no suspension after it (Huly QB-1283).
     */
    qb::io::async::task<attempt_outcome>
    handshake_(liveness alive, std::uint64_t epoch) {
        const std::uint64_t id      = _gate->live;
        auto                startup = _startup;
        co_await slot_awaiter<startup_slot>{startup};
        if (alive.finished() || epoch != _epoch)
            co_return attempt_outcome::cancelled;
        if (startup->outcome == startup_outcome::refused)
            co_return finish_attempt_(attempt_outcome::refused);
        // A FATAL read with the startup's last message -- a ReadyForQuery and a 57P01 in one read -- ended the session
        // before this resumed: no hook runs over it, no replay is awaited (Huly QB-1283).
        if (startup->outcome != startup_outcome::up || !handshake_live_(id) || _server_failed)
            co_return finish_attempt_(attempt_outcome::transport_failed);
        if (_hs_hook) {
            // The hook runs in a frame of its own, with a copy of the closure (it may be replaced while it runs): the
            // handshake waits here, and what ends the attempt -- its link dropped, at the deadline and at a
            // disconnect() too; the destruction -- ends this wait. A hook that has not ended by then is cancelled
            // where it waits, and so is the hook of a handshake whose frame is destroyed while it waits.
            auto state    = std::make_shared<hook_state>();
            state->runner = qb::io::async::coro_scheduler().spawn_tracked(
                run_hook_({_ended, alive, _hs_hook->value}, handshake_session{*root_transaction(), _gate, id}, {state, state->runner}));
            co_await hook_awaiter{*this, alive, state};
            if (alive.finished() || epoch != _epoch)
                co_return attempt_outcome::cancelled;
            if (!handshake_live_(id) || _server_failed) // the link went away under the hook, or a FATAL ended the session
                co_return finish_attempt_(attempt_outcome::transport_failed);
            if (!state->verdict) {
                _refusal = hook_refusal_(state->why);
                co_return finish_attempt_(attempt_outcome::refused);
            }
        }
        if (auto replay = _replay) {
            co_await slot_awaiter<replay_slot>{replay};
            if (alive.finished() || epoch != _epoch)
                co_return attempt_outcome::cancelled;
            if (!handshake_live_(id) || _server_failed) // a FATAL answered the replay, or followed its answer
                co_return finish_attempt_(attempt_outcome::transport_failed);
            if (replay->error) {
                QB_LOG_WARN("[pgsql] LISTEN replay failed: " << replay->error->what());
                own_error_(std::move(*replay->error));
                _server_failed = true; // the link's loss that finish_attempt_() causes keeps it (QB-1283)
                _server_error  = copy_error(_error);
                co_return finish_attempt_(attempt_outcome::transport_failed);
            }
        }
        enter_ready_();
        co_return attempt_outcome::ready;
    }

    /// The hook's refusal: its verdict stands where the memory for its words is refused.
    [[nodiscard]] static error::db_error
    hook_refusal_(std::string const &why) noexcept {
        try {
            return error::connection_error{
                why.empty() ? std::string{"the handshake hook refused the connection"} : "the handshake hook threw: " + why
            };
        } catch (std::bad_alloc const &) {
            return copy_error(refused_memory());
        }
    }

    /// An attempt that ends before ready leaves no handshake live and no link.
    attempt_outcome
    finish_attempt_(attempt_outcome outcome) {
        _gate->live = 0;
        _startup.reset();
        _replay.reset();
        // The attempt's exchange ends with its link, in on(disconnected) -- its one owner, which drop_link_() reaches.
        connect_deadline_timer_.reset();
        // A link already gone keeps the cause it went with, one still open the cause named for it (Huly QB-1444).
        drop_link_(_cause_set ? _drop_cause : qb::io::down_reason::peer);
        return outcome;
    }

    /// Start a lifecycle from idle or down, or say why not. error() is NOT reset here -- a failure callback of a lost
    /// link that connects runs before the on_disconnected hook, which reads the loss there --: `_error_stale` says that
    /// what it holds is an earlier lifecycle's, until an attempt of this one ends with its error or installs its link.
    /// Read by disconnect() alone, while such an attempt is being made (Huly QB-1283).
    /// `start(epoch)` spawns what drives the lifecycle, which runs from the loop. It goes first: refused its memory, no
    /// lifecycle has begun, and the caller is told by what is thrown (Huly QB-1284).
    /// `given`: the options the call carries. They become the connection's here, once the lifecycle has begun and before
    /// anything of it runs -- never for a call that finds the connection busy or ready, nor for one whose lifecycle does
    /// not begin: refused the memory of what drives it, nothing was installed; refused by the consumer's hook, which
    /// throws, the connection's are put back (Huly QB-1284).
    template <typename Start>
    [[nodiscard]] bool
    begin_lifecycle_(Start &&start, given_options *given = nullptr) {
        if (_state != qb::io::connection_state::idle && _state != qb::io::connection_state::down)
            return false; // a connection, a handshake or a run is in progress: it owns the state
        std::forward<Start>(start)(_epoch + 1);
        const auto before    = _state;
        const bool stayed    = _stay_down;
        const bool stale     = _error_stale;
        const auto keepalive = _keepalive;
        ++_epoch;
        ++_lifecycle; // a teardown of an earlier link that runs from here on writes nothing in error()
        _stay_down   = false;
        _error_stale = true;
        _state       = qb::io::connection_state::connecting;
        if (given != nullptr)
            take_options_(*given);
        try {
            consumer_([](auto &consumer) { consumer.on_pg_notify_lifecycle_start(); });
        } catch (...) {
            ++_epoch; // what was spawned steps aside
            _adopted.reset();
            if (given != nullptr) {
                std::swap(conn_opts_, given->options); // take_options_() left the connection's there
                _keepalive = keepalive;
            }
            _stay_down   = stayed;
            _error_stale = stale;
            _state       = before;
            throw;
        }
        return true;
    }

    /// `began`: when the connect() was accepted -- its attempt's clock starts there, not when this first runs.
    qb::io::async::task<void>
    connect_flow_(RetryPolicy policy, std::shared_ptr<connect_completion> done, liveness alive, std::uint64_t epoch, qb::mono_time began) {
        bool ok = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::single, alive, epoch, began);
        } catch (...) {
            end_run_(run_mode::single, alive, epoch);
        }
        done->settle(ok && alive.alive() && _state == qb::io::connection_state::ready);
    }

    /// Start one connect() attempt for `done`, under `given` when its call carries options; false when the client was
    /// busy (nothing started, nothing installed).
    bool
    begin_connect_(given_options *given, qb::duration timeout, std::shared_ptr<connect_completion> done) {
        return begin_lifecycle_(
            [&](std::uint64_t epoch) {
                auto policy =
                    RetryPolicy{}.with_max_attempts(1).with_connect_timeout(attempt_timeout_(timeout, given ? &given->options : nullptr));
                qb::io::async::coro_scheduler().spawn(connect_flow_(std::move(policy), std::move(done), _alive, epoch, qb::mono_now()));
            },
            given);
    }

    /// Start a lifecycle on a transport connect(dsn, raw_io) was given, under the options given with it; false when busy
    /// or ready (nothing taken, nothing installed).
    bool
    begin_adopt_(typename QB_IO_::transport_io_type &&raw_io, given_options *given, qb::duration timeout,
                 std::shared_ptr<connect_completion> done) {
        return begin_lifecycle_(
            [&](std::uint64_t epoch) {
                _adopted.emplace(std::move(raw_io));
                auto               unused = qb::scope_guard([this] { _adopted.reset(); });
                const qb::duration limit  = attempt_timeout_(timeout, given ? &given->options : nullptr);
                qb::io::async::coro_scheduler().spawn(
                    adopted_flow_(limit, attempt_deadline_(qb::mono_now(), limit), std::move(done), _alive, epoch));
                unused.dismiss();
            },
            given);
    }

    /// One attempt on the adopted transport: the handshake on it, or down -- never a dial of the DSN. `until`: its one
    /// deadline, `limit` after the adoption was accepted.
    qb::io::async::task<void>
    adopted_flow_(qb::duration limit, qb::mono_time until, std::shared_ptr<connect_completion> done, liveness alive, std::uint64_t epoch) {
        if (alive.finished() || epoch != _epoch) {
            done->settle(false);
            co_return;
        }
        auto given = std::move(*_adopted); // this frame's: whatever ends the adoption closes it
        _adopted.reset();
        auto outcome = attempt_outcome::cancelled;
        try {
            outcome = co_await adopt_(given, limit, until, alive, epoch);
        } catch (...) {
            outcome = attempt_threw_(alive, epoch);
        }
        if (alive.finished()) {
            done->settle(false);
            co_return;
        }
        if (epoch == _epoch && outcome != attempt_outcome::ready && outcome != attempt_outcome::cancelled)
            enter_down_(outcome == attempt_outcome::refused ? qb::io::down_reason::handshake_refused : _loss_cause);
        done->settle(outcome == attempt_outcome::ready && _state == qb::io::connection_state::ready);
    }

    /// The attempt itself, on the transport its caller holds, before `until`: the wait for the last link's end and the
    /// handshake share that one deadline, as an attempt's steps do (attempt_()).
    qb::io::async::task<attempt_outcome>
    adopt_(typename QB_IO_::transport_io_type &sock, qb::duration limit, qb::mono_time until, liveness alive, std::uint64_t epoch) {
        // The caller ran the loop under the dispatch or the callback it called from: as an attempt waits (attempt_()).
        bool              held = false;
        link_free_awaiter link_free{*this, until};
        while (!held && !link_installable_()) {
            const bool in_time = co_await link_free;
            if (alive.finished() || epoch != _epoch)
                co_return attempt_outcome::cancelled; // superseded while it waited: the call that did it owns the state
            held = !in_time;                          // the deadline fell: the adoption is over, whatever holds the link then
        }
        if (auto refusal = options_refusal_()) [[unlikely]] {
            QB_LOG_CRIT("[pgsql] " << refusal->what());
            _refusal = *refusal; // nothing is sent on the given transport, which its holder closes (Huly QB-1283)
            co_return attempt_outcome::refused;
        }
        if (held) {
            own_error_(link_held_());
            _loss_cause = qb::io::down_reason::peer; // the holder closes the transport: no session began on it
            co_return attempt_outcome::transport_failed;
        }
        if (!sock.is_open()) {
            own_error_(error::connection_error{"the transport given to connect(dsn, raw_io) is not open"});
            _loss_cause = qb::io::down_reason::peer;
            co_return attempt_outcome::transport_failed;
        }
        const qb::duration for_handshake = left_until_(until);
        if (for_handshake <= qb::duration::zero()) [[unlikely]]
            co_return out_of_time_(); // the holder closes the transport: no StartupMessage left on it
        install_link_(std::move(sock), limit, for_handshake);
        co_return co_await handshake_(alive, epoch);
    }

    /// The connection's part of a LISTEN / UNLISTEN that `listen()` / `unlisten()` / `unlisten_all()` ran.
    void
    on_subscription_changed(subscription_change change, std::string_view channel) override {
        _raw_listen_seen = false; // the CommandComplete "LISTEN" was this call's
        switch (change) {
            case subscription_change::listen:
                _listened.emplace(channel);
                break;
            case subscription_change::unlisten:
                if (auto it = _listened.find(channel); it != _listened.end())
                    _listened.erase(it);
                break;
            case subscription_change::unlisten_all:
                _listened.clear();
                break;
        }
    }

    /// A CommandComplete "LISTEN" that no API call claimed by ReadyForQuery was raw SQL: not replayed.
    QB_NOINLINE QB_COLD void
    note_raw_listen_() noexcept {
        _raw_listen_seen = false;
        if (_state != qb::io::connection_state::ready)
            return; // a LISTEN of the handshake hook runs again with the hook on every session
        if (std::exchange(_raw_listen_logged, true))
            return;
        QB_LOG_DEBUG("[pgsql] a LISTEN written as SQL is not replayed after a reconnection; use listen(channel), which is");
    }

    /**
     * @brief Creates a startup message for PostgreSQL connection
     *
     * Builds the startup message according to the PostgreSQL protocol specification.
     * The message includes:
     * - Protocol version
     * - User authentication information
     * - Target database name
     * - Client parameters and options
     *
     * @param m Message object to populate with startup information
     */
    void
    create_startup_message(message &m) {
        m.write(PROTOCOL_VERSION);
        // Startup packet: null-terminated name=value pairs (PostgreSQL wire protocol), read by options_refusal_() first.
        // write(std::string) appends the required '\0' terminator; write_sv does not.
        m.write(std::string(options::USER));
        m.write(conn_opts_.user);
        m.write(std::string(options::DATABASE));
        m.write(conn_opts_.database);

        for (auto &opt : client_opts_) {
            m.write(opt.first);
            m.write(opt.second);
        }
        // trailing terminator
        m.write('\0');
    }

    /**
     * @brief Sends the startup message to the PostgreSQL server
     */
    void
    send_startup_message() {
        message m(empty_tag);
        create_startup_message(m);
        send_message(m);
    }

    /**
     * @brief Handles new command events in the transaction: the program's call that queues it, outside the callbacks of
     *        this connection, makes an earlier failure of its own call an earlier operation's (hook_failed_in_call()) (QB-1283)
     */
    void on_new_command() final;
    [[nodiscard]] bool
    hook_take_back(Transaction *first, hook_key) noexcept override {
        return _current_command != first || (!_query_sent && first->next_query() != nullptr);
    }
    [[nodiscard]] bool hook_go_on(hook_key) noexcept override;

    /**
     * @brief Handles sub-command status updates
     *
     * Propagates leaf `ResultQuery` / nested command outcomes to the root `Transaction`
     * so `await()` and `status::operator bool` reflect failures (not only child `_result`).
     */
    void
    on_sub_command_status(bool status) final {
        Transaction::on_sub_command_status(status);
    }

    /// Root `Transaction` for this connection (never null while `Database` lives).
    Transaction *
    root_transaction() noexcept {
        return static_cast<Transaction *>(static_cast<Database<QB_IO_, NotifyDerived> *>(this));
    }

    Transaction *_current_command           = this;    ///< Current transaction being processed
    ISqlQuery   *_current_query             = nullptr; ///< Current query being executed
    bool         _ready_for_query           = false;   ///< Flag indicating if ready for next query
    bool         _first_tag                 = true;    ///< No CommandComplete of the query in flight was read yet
    bool         _last_txn_failed           = false;   ///< The last block a statement ended had failed (last_transaction_failed())
    unsigned     _block_begins_queued       = 0;       ///< The units' BEGINs queued and not answered (block_begin_queued())
    unsigned     _completion_callback_depth = 0;       ///< Keep a callback's Transaction owner alive until it returns
    unsigned     _drain_depth               = 0;       ///< fail_all_pending_counted() on the stack: it runs failure callbacks
    enum class DeferredDisconnect { none, client, transport };
    DeferredDisconnect _deferred_disconnect = DeferredDisconnect::none;

    /// Whether a link may be installed now: the last link's teardown is over, and no completion callback of this
    /// connection is on the stack -- a query's or a fluent one, whoever called it, nor a failure callback of a drain
    /// (Huly QB-1278, QB-1283). What `link_free_awaiter` waits for.
    [[nodiscard]] bool
    link_installable_() const noexcept {
        return !_link_ending && (_completion_callback_depth | _drain_depth) == 0;
    }

    /// The error of an attempt whose link could not be installed within its deadline: what holds it -- or, read once what
    /// held it has ended, between the deadline and this attempt's turn, that the deadline fell while it waited.
    [[nodiscard]] error::connection_error
    link_held_() const {
        return error::connection_error{
            _link_ending ? "connection timeout: the last link's teardown was not over at the attempt's deadline"
            : (_completion_callback_depth | _drain_depth) != 0
                ? "connection timeout: a completion callback of this connection had not returned at "
                  "the attempt's deadline"
                : "connection timeout: the attempt's deadline fell while it waited for the last link's teardown "
                  "or for a completion callback of this connection"
        };
    }

    /// What waited to install a link goes on, from the scheduler's next drain: called where what held the link ends --
    /// the teardown (`on(event::dispose&&)`), and the outermost completion callback's return, its deferred drain done.
    void
    release_link_waiters_() {
        if (!link_installable_())
            return;
        auto waiters = std::exchange(_link_gate->waiters, {});
        for (const auto waiter : waiters)
            qb::io::async::resume_via_current(waiter);
    }

    // --- Observability (Huly QB-115) -----------------------------------------------------------
    ::qb::pg::stats                                                    _stats{};            ///< The counts kept here; prepared_* are storage_'s
    detail::hook_of<std::function<void(::qb::pg::query_info const &)>> _query_hook{};       ///< on_query_complete; empty: nothing is reported
    qb::mono_time                                                      _query_sent_at{};    ///< When the current query's message was written
    bool                                                               _query_sent = false; ///< The current query left the client
    qb::mono_time                                                      _ready_clock{};      ///< The clock, read once per ReadyForQuery handler
    bool _ready_clock_set = false;                                                          ///< Inside that handler: _ready_clock is the time

    /// The time: inside a ReadyForQuery handler the instant read on entry, which the query it completes
    /// and the next one it sends share -- one clock read per query on a busy connection.
    [[nodiscard]] qb::mono_time
    clock_now() const noexcept {
        return _ready_clock_set ? _ready_clock : qb::mono_now();
    }

    /**
     * @brief One query completed: counted, and reported to the `on_query_complete` hook if any.
     * @param query The query
     * @param sent Whether its message left the client (its duration is then measured)
     * @param err Its failure; null on success
     */
    void
    count_query(ISqlQuery const &query, bool sent, error::db_error const *err) noexcept {
        ++_stats.queries;
        if (err)
            ++_stats.errors;
        qb::duration took{};
        if (sent) {
            took                       = clock_now() - _query_sent_at;
            _stats.last_query_duration = took;
        }
        if (_query_hook) [[unlikely]]
            report_query(query, took, err);
    }

    /// Out of line and cold: without a hook a completion pays one branch. An exception escaping the
    /// hook is contained and logged -- the hook runs inside the protocol handler.
    QB_NOINLINE QB_COLD void
    report_query(ISqlQuery const &query, qb::duration took, error::db_error const *err) noexcept {
        try {
            auto info     = query.describe();
            info.duration = took;
            info.ok       = err == nullptr;
            info.error    = err;
            _query_hook->value(info); // replaced while it runs, it waits in `_ended`
        } catch (std::exception const &e) {
            QB_LOG_WARN("[pgsql] on_query_complete hook threw: " << e.what());
        } catch (...) {
            QB_LOG_WARN("[pgsql] on_query_complete hook threw a non-std exception");
        }
    }

    /// Counts the queries a disconnect drains. The one in flight, failed before them, is among them only where that threw
    /// before its pop: `sent`, which left the client.
    struct drain_counter final : drained_query_observer {
        Database              &db;
        ISqlQuery const *const sent;

        drain_counter(Database &owner, ISqlQuery const *left) noexcept
            : db(owner)
            , sent(left) {}

        void
        on_drained_query(ISqlQuery const &query, error::db_error const &err) noexcept override {
            // What the callback drained before this one pushed or threw is not the connection's word. A session's end is
            // where it is put back -- before each callback of the drain, at the drain's end, around a hook --: on a live
            // session what a fluent callback threw is that block's failure, which error() and await() report, and stays.
            db.restore_error_();
            db.count_query(query, &query == sent, &err);
        }

        void
        hook_drained_node(hook_key) noexcept override {
            db.restore_error_(); // a fluent `.error()` READS error() as its node goes
        }
    };

    /// Counts the statements a failed node refuses -- completed queries that never left the client (Huly QB-1283).
    struct refusal_counter final : drained_query_observer {
        Database &db;

        explicit refusal_counter(Database &owner) noexcept
            : db(owner) {}

        void
        on_drained_query(ISqlQuery const &query, error::db_error const &err) noexcept override {
            db.count_query(query, false, &err);
        }

        void
        hook_drained_node(hook_key) noexcept override {}
    };
    refusal_counter _refusals{*this};

    [[nodiscard]] drained_query_observer *
    hook_refusal_observer(hook_key) noexcept override {
        return &_refusals;
    }

    /// Fail every queued query, each counted and reported (QB-115): one still in flight -- sent after a FATAL read with none in
    /// flight, or beside a LISTEN replay that failed -- through the node that owns it, a block's end told its outcome unknown;
    /// then the others, whose drain destroys the nodes: the root is current and nothing is in flight before it, whatever
    /// threw -- a query its node could not be told through (the text of its outcome, an allocation refused) is still queued
    /// there, and is told with them. Their callbacks are completion callbacks (no link installed under one); what waited
    /// goes on after them (finish_query_callback()) (Huly QB-1283).
    void
    fail_all_pending_counted(error::db_error const &err) {
        if (_current_query != nullptr) [[unlikely]]
            fail_query_in_flight_contained_(err);
        _current_command       = root_transaction();
        auto const *const left = std::exchange(_current_query, nullptr);
        drain_counter     counter{*this, std::exchange(_query_sent, false) ? left : nullptr};
        ++_drain_depth;
        auto drained = qb::scope_guard([this] { --_drain_depth; });
        root_transaction()->fail_all_pending(err, &counter); // a unit's watched block was let go before: note_session_end_()
        restore_error_();                                    // nor what the last one did
    }
    /// The query in flight failed by the drain, its error callback's exception contained as the drain's are (QB-1283).
    void fail_query_in_flight_contained_(error::db_error const &err) noexcept;

    /// Write one protocol message, counting the bytes the output buffer took.
    void
    send_message(message const &m) {
        const auto before = this->out().size();
        *this << m;
        const auto after = this->out().size();
        if (after > before)
            _stats.bytes_sent += static_cast<std::uint64_t>(after - before);
    }

    /// A completion callback returned. The outermost one's return runs the drain a disconnect() or a link's loss
    /// deferred under it, then lets go what waited for it to install a link (`link_free_awaiter`).
    void
    finish_query_callback() {
        if (--_completion_callback_depth != 0)
            return;
        if (_deferred_disconnect != DeferredDisconnect::none) {
            const auto reason    = _deferred_disconnect;
            _deferred_disconnect = DeferredDisconnect::none;
            if (reason == DeferredDisconnect::client) {
                fail_all_pending_counted(end_words::get().by_client);
            } else {
                fail_all_pending_counted(end_words::get().lost);
            }
            // Nothing is in flight, and the root is current: fail_all_pending_counted().
            _replan          = replan_phase::none;
            _ready_for_query = false;
        }
        if (!_link_gate->waiters.empty()) [[unlikely]]
            release_link_waiters_();
    }

    /**
     * @brief Finds the next transaction to execute
     *
     * Recursively traverses the transaction tree to find the
     * deepest (leaf) transaction that should be executed next.
     *
     * @param cmd Current transaction
     * @return Transaction* Next transaction to execute
     */
    static Transaction *
    next_transaction(Transaction *cmd) {
        if (!cmd)
            return nullptr;
        auto *const sub = cmd->_sub_commands.empty() ? nullptr : cmd->_sub_commands.front().get(); // read, not called
        if (!sub)
            return cmd;
        else
            return next_transaction(sub);
    }

    /**
     * @brief Processes a query in the transaction
     *
     * Fetches and executes the next query from the given transaction.
     * If no more queries are in the current transaction, moves to parent.
     *
     * @param cmd Transaction containing the query
     * @return bool true if a query was processed, false if no queries remain
     */
    bool
    process_query(Transaction *cmd) {
        _ready_for_query = false;
        if (!_session_live)
            return false;
        // Never under a completion callback of this connection: the Transaction that owns it is the front of the queue
        // until it returns, and advancing popped it -- destroyed under its own callback. Only a callback called outside
        // the read dispatch (the client's own refusal, a fluent one run from its call) that runs the loop gets here, on
        // a ReadyForQuery no query asked for; the frame that called it goes on with the queue when it returns (QB-1283).
        if (_completion_callback_depth != 0) [[unlikely]]
            return false;
        if (!cmd)
            cmd = root_transaction();
        _current_command = next_transaction(cmd);
        if (!_current_command)
            _current_command = root_transaction();
        // A node below the root that has already failed -- a begin or a savepoint callback that threw after queuing --
        // sends nothing more: what it queued is told "not sent", and it leaves its parent as a failed node does, kept
        // alive by its closing node until its ROLLBACK / ROLLBACK TO is answered (QB-1283).
        Transaction *failed = nullptr;
        for (auto *node = _current_command; node != nullptr && node->_parent != nullptr; node = node->_parent)
            if (node->hook_failed_block(hook_key{}))
                failed = node;
        if (failed != nullptr) [[unlikely]] {
            auto *parent = failed->parent();
            {
                ++_completion_callback_depth;
                auto        callback_guard = qb::scope_guard([this] { finish_query_callback(); });
                auto *const closer         = failed->hook_closer(hook_key{});
                failed->fail_queued(
                    [failed, closer] {
                        return error::client_error{
                            std::string{
                                closer != nullptr ? "not sent: the block it was queued in had failed -- "
                                                  : "not sent: the statement it was queued under had failed -- "
                            }
                            + failed->error().what()
                        };
                    },
                    &_refusals); // a completed query: counted, and told to on_query_complete
                auto popped = parent->pop_transaction();
                if (closer != nullptr)
                    closer->hook_keep(std::move(popped), hook_key{}); // alive until its ROLLBACK / ROLLBACK TO is answered
                else
                    parent->let_go_(std::move(popped));
            }
            return _session_live && process_query(parent);
        }
        // A unit's or a stream's own BEGIN goes on the wire only where no block is open at its turn -- the status of the
        // last ReadyForQuery, the server's word: a block opened meanwhile by begin(), the fluent Begin or a BEGIN in a
        // string is never entered by that BEGIN, its mode or its SET LOCAL. The unit is refused, the stream joins the open
        // block as where it finds one; nothing is sent. Its node drops that BEGIN and tells its owner as a completion
        // does, under the callback counter, then leaves its parent as a finished node does. Only such a node -- a flag it
        // carries, read without a call -- takes this path: every other statement pays the flag's test (Huly QB-1283).
        if (_current_command->turn_check_()) [[unlikely]] {
            {
                ++_completion_callback_depth;
                auto callback_guard = qb::scope_guard([this] { finish_query_callback(); });
                _current_command->hook_at_its_turn(_txn_status != 'I', hook_key{});
            }
            if (!_session_live)
                return false;
        }
        _current_query = _current_command->next_query();
        // A COPY source/sink is reserved when its coroutine queues SQL, but only
        // the matching query may use it. An older plain COPY can be ahead of it.
        _active_copy_operation = (_copy_operation && _copy_operation->query == _current_query) ? _copy_operation : nullptr;

        if (_current_query) {
            if (qb::likely(_current_query->is_valid())) {
                _query_bound   = false;
                _first_tag     = true;               // the next CommandComplete is this query's first
                _settings_kept = false;              // sent with what the session has reported by now
                _block_kept    = false;              // and in the block open now
                if (_lost_block != 0) [[unlikely]] { // the trace of a plain block lost
                    if (const auto turn = end_lost_block_(); turn != lost_turn::goes_on)
                        return turn == lost_turn::sent || (_session_live && process_query(_current_command));
                }
                if (storage_.has_stale()) [[unlikely]] {
                    if (reprepare_before_execute_())
                        return true;
                }
                // Marked sent once its message is made: what throws there leaves the statement to the call that queued it,
                // which takes it back (push_threw_()) (Huly QB-1283).
                std::optional<error::client_error> refusal; // told once out of the handler: its callback may start anything
                try {
                    const auto msg = _current_query->get();
                    _query_sent_at = clock_now();
                    _query_sent    = true;
                    send_message(msg);
                    return true;
                } catch (std::bad_alloc const &) {
                    if (!_query_sent)
                        tell_unsent_end_();
                    throw;
                } catch (error::client_error const &why) { // no message can say it (Huly QB-1284)
                    refusal.emplace(why);
                }
                return refuse_current_query_(*refusal);
            } else {
                QB_LOG_DEBUG("[pgsql] error processing query not valid");
                return refuse_current_query_(error::client_error{"query couldn't be processed check logs for more infos"});
            }
        } else if (_current_command->_parent) {
            auto next_cmd = _current_command->_parent;
            do {
                // pop_transaction() runs fluent callbacks in on_before_pop(). A callback can
                // disconnect: defer draining the parent until no code below still reads next_cmd.
                ++_completion_callback_depth;
                auto callback_guard = qb::scope_guard([this] { finish_query_callback(); });
                // A node that failed leaves with work still queued on it -- a statement's callback whose statement
                // failed, a block's ROLLBACK goes the other way (process_query) --: not sent, each statement told (QB-1283).
                if (auto *leaving = next_cmd->_sub_commands.empty() ? nullptr : next_cmd->_sub_commands.front().get();
                    leaving != nullptr && !leaving->_result) [[unlikely]]
                    leaving->fail_queued(
                        [leaving] {
                            return error::client_error{
                                std::string{"not sent: the statement it was queued under had failed -- "} + leaving->error().what()
                            };
                        },
                        &_refusals);
                next_cmd->let_go_(next_cmd->pop_transaction());
                if (!_session_live)
                    return false;
                // A node that failed inside the pop of one of its children (a `.then()` that threw) takes a failed
                // node's own step, at once: what it queued is refused, a block kept.
                if (next_cmd->_result || next_cmd->hook_failed_block(hook_key{}))
                    break;
                next_cmd = next_cmd->_parent;
            } while (next_cmd);

            return process_query(next_cmd);
        }
        return false;
    }

    /**
     * @brief The query at hand is not sent: its error callback is told why, and the queue goes on.
     * @param refusal The reason: a value of the caller's, never error() itself, which a disconnect() the callback makes
     *        rewrites (QB-1283). Made before anything is told: what throws there is memory refused, not the callback.
     * @return as process_query()
     */
    QB_NOINLINE QB_COLD bool
    refuse_current_query_(error::client_error const &refusal) {
        // A callback that THROWS, called from execute(): the queue goes on as if it had returned, then the
        // exception reaches the caller -- it left `_ready_for_query` false on a live session, and every later
        // query waited for a ReadyForQuery no query had asked for. A second refusal reached as the queue goes
        // on, whose callback throws too: that later exception is the one the caller gets. Under a handler of
        // the read dispatch of this connection -- whoever called execute() under it -- nothing more is SENT
        // from here: the exception leaves at once, the session left ready to send (nothing was dispatched).
        // Where it reaches qb-io it ends the link, whose loss fails the queue; a handler that contains it
        // (on_notify, on_notice) returns to a session that goes on, and on(message) then gives the queue its
        // next step, containing what a refusal reached there throws (QB-1283).
        std::exception_ptr thrown;
        try {
            on_error_query(refusal);
        } catch (...) {
            if (_dispatching != dispatch_state::off) {
                _ready_for_query = _session_live;
                _dispatching     = dispatch_state::refused;
                throw;
            }
            thrown = std::current_exception();
        }
        bool dispatched = false;
        if (_session_live) {
            try {
                dispatched = process_query(_current_command);
            } catch (...) {
                // What it queued could not be sent: told to it (go_on_()), and the callback's exception is the caller's.
                if (!thrown || !hook_go_on(hook_key{}))
                    throw;
                dispatched = true; // or the session is ready already
            }
            if (!dispatched && _session_live)
                _ready_for_query = true;
        }
        if (thrown) [[unlikely]]
            std::rethrow_exception(thrown);
        return dispatched;
    }

    // A closing query whose bytes cannot be made has no caller left. Tell it before the link ends (Huly QB-1284).
    QB_NOINLINE QB_COLD void
    tell_unsent_end_() {
        switch (_current_query->describe().kind) {
            case query_kind::commit:
            case query_kind::rollback:
            case query_kind::release_savepoint:
            case query_kind::rollback_savepoint:
                fail_current_query_(refused_memory());
                break;
            default:
                break;
        }
    }

    /// A dispatch threw with nothing in flight, and the session not put back: the queue is, and goes on -- outside the read
    /// dispatch at once, under it when the handler has returned (on(message)'s last step). A statement whose own call had
    /// returned -- an error callback queued it -- is tried again, then told it was not sent, by an error no refused memory
    /// prevents; what its callback throws is contained, as on(message) contains it (Huly QB-1283).
    void go_on_() noexcept;

    /**
     * @brief Processes queries if the client is ready
     */
    void
    process_if_query_ready() {
        if (_ready_for_query && _session_live) {
            const bool dispatched = process_query(_current_command);
            if (!dispatched && _session_live)
                _ready_for_query = true;
        }
    }

    /**
     * @brief Handles successful query completion
     */
    void
    on_success_query() {
        if (!_current_query)
            return;
        _replan = replan_phase::none;
        if (!_current_command) {
            _current_query = nullptr;
            _query_sent    = false;
            return;
        }
        // The guard first: the query -- the user's closures and what they captured -- is destroyed under the counter,
        // before the guard lets go what waited.
        ++_completion_callback_depth;
        auto callback_guard = qb::scope_guard([this] { finish_query_callback(); });
        auto query          = _current_command->pop_query();
        _current_query      = nullptr; // a callback may disconnect and re-enter error handling
        count_query(*query, std::exchange(_query_sent, false), nullptr);
        query->on_success();
    }

    /**
     * @brief Handles query error
     *
     * @param err Error information
     */
    void
    on_error_query(error::db_error const &err) {
        own_error_(copy_error(err));
        fail_current_query_(err);
    }

    /// Fails the query in flight with `err`, error() left as it is: for a caller that has said the connection's word
    /// itself -- a client's end, a loss -- and hands the query another error (QB-1283).
    void
    fail_current_query_(error::db_error const &err) {
        if (!_current_query)
            return;
        _replan = replan_phase::none;
        if (!_current_command) {
            _current_query = nullptr;
            _query_sent    = false;
            return;
        }
        _current_command->query_failed(err); // recorded before its callback runs (QB-1283)
        ++_completion_callback_depth;        // the guard first, as in on_success_query()
        auto callback_guard = qb::scope_guard([this] { finish_query_callback(); });
        auto query          = _current_command->pop_query();
        _current_query      = nullptr;
        count_query(*query, std::exchange(_query_sent, false), &err);
        query->on_error(err);
    }

private:
    /// Everything an authentication exchange keeps for ONE link: a SCRAM state machine of libpq's four states. The install
    /// of a link REPLACES it by a fresh one (install_link_(), prepare_reconnect()), so no part of a link's exchange can
    /// outlive that link -- a member added later included. Each SCRAM message is accepted only in the state that
    /// expects it; the server's signature is verified against the keys THIS exchange derived (Huly QB-1286).
    struct auth_exchange {
        enum class step : std::uint8_t {
            none,              ///< no SASL exchange on this link: an AuthenticationSASL may begin one
            client_first_sent, ///< the client-first left: only AuthenticationSASLContinue is expected
            proof_sent,        ///< the client's proof left: only AuthenticationSASLFinal is expected
            finished,          ///< the server's signature verified against this exchange's keys
        };
        step                       state     = step::none;
        bool                       requested = false;         ///< the server asked for a method on this link (AuthenticationOk alone: none)
        std::string                mechanism;                 ///< the SASL mechanism the client chose
        std::string                gs2_header;                ///< chosen at the client-first (`n,,` / `y,,` / `p=tls-server-end-point,,`)
        std::vector<unsigned char> binding_data;              ///< the tls-server-end-point hash sent (-PLUS); empty when unbound
        std::string                nonce;                     ///< the client nonce of the client-first
        std::vector<std::uint8_t>  salted_password;           ///< derived for the proof: the key the server's signature is checked with
        std::string                auth_message;              ///< the AuthMessage of the proof
        bool                       ok                = false; ///< AuthenticationOk accepted: no request is answered after it
        bool                       password_answered = false; ///< this link answered a cleartext or MD5 request: only Ok or an error may follow
        bool                       cleartext_answered = false; ///< that request was a cleartext one: another may follow (PAM)
        bool                       negotiated         = false; ///< this link's NegotiateProtocolVersion was read: it has one at most

        /// The exchange is over: what it derived from the password leaves the memory, and nothing reads it any more.
        void
        finish() noexcept {
#ifdef QB_HAS_SSL
            OPENSSL_cleanse(salted_password.data(), salted_password.size());
#endif
            std::vector<std::uint8_t>{}.swap(salted_password);
            std::string{}.swap(auth_message);
            std::string{}.swap(nonce);
            state = step::finished;
        }

        /// The exchange FINISHED with SCRAM-SHA-256-PLUS and a binding sent (libpq's channel_bound()).
        [[nodiscard]] bool
        bound() const noexcept {
            return state == step::finished && mechanism == "SCRAM-SHA-256-PLUS" && gs2_header.rfind("p=", 0) == 0 && !binding_data.empty();
        }
    };
    /// The exchange of the link installed, made with it and destroyed where it ends: none without a link (Huly QB-1286).
    std::optional<auth_exchange> _auth;

    /// What a state of the exchange is called in a refusal.
    [[nodiscard]] static char const *
    step_name_(typename auth_exchange::step s) noexcept {
        switch (s) {
            case auth_exchange::step::none:
                return "no SASL exchange began on this link";
            case auth_exchange::step::client_first_sent:
                return "the client-first sent, the server-first awaited";
            case auth_exchange::step::proof_sent:
                return "the proof sent, the server's final message awaited";
            default:
                return "the exchange finished";
        }
    }

    /// channel_binding and require_auth as connect() validated them (options_refusal_()) (Huly QB-1283).
    using binding_mode = qb::pg::channel_binding_mode;
    enum auth_method : std::uint8_t {
        method_password = qb::pg::detail::auth_password,
        method_md5      = qb::pg::detail::auth_md5,
        method_scram    = qb::pg::detail::auth_scram,
        method_gss      = qb::pg::detail::auth_gss,
        method_sspi     = qb::pg::detail::auth_sspi,
        method_none     = qb::pg::detail::auth_none,
        method_oauth    = qb::pg::detail::auth_oauth
    };
    binding_mode _binding       = binding_mode::prefer;
    std::uint8_t _auth_accepted = 0xff; ///< the methods require_auth accepts (every one when it is unset)
    struct CopyOperation {
        using sink_hook   = detail::hook_of<std::function<void(std::string_view)>>;
        using source_hook = detail::hook_of<std::function<std::optional<std::string>()>>;
        struct SinkInvocation {
            CopyOperation                 &owner;
            std::shared_ptr<CopyOperation> owner_pin;
            bool                           outermost;

            explicit SinkInvocation(CopyOperation &operation) noexcept
                : owner(operation)
                , outermost(!owner.sink_invocation) {
                if (outermost)
                    owner.sink_invocation = this;
            }

            ~SinkInvocation() noexcept {
                // Clear the stack pointer before the pin releases the
                // operation. Nested calls share the outermost invocation's lifetime.
                if (outermost)
                    owner.sink_invocation = nullptr;
            }

            SinkInvocation(SinkInvocation const &)            = delete;
            SinkInvocation &operator=(SinkInvocation const &) = delete;
        };

        sink_hook       sink;
        source_hook     source;
        ISqlQuery      *query{};
        SinkInvocation *sink_invocation{};
    };
    // The query callbacks release the reservation. A cancelled coroutine detaches its
    // user callback immediately, but its SQL may still be in flight and must not let a
    // later COPY's callback answer the old server response.
    std::shared_ptr<CopyOperation> _copy_operation;
    std::shared_ptr<CopyOperation> _active_copy_operation;

    void
    finish_copy(std::shared_ptr<CopyOperation> const &owner) {
        // Snapshot identity before moving a connection-owned handle: owner may
        // alias it. Retention is only needed when completion re-enters a sink.
        auto *const copy       = owner.get();
        auto *const invocation = copy->sink_invocation;
        if (invocation && !invocation->owner_pin) {
            if (_active_copy_operation.get() == copy)
                invocation->owner_pin = std::move(_active_copy_operation);
            else if (_copy_operation.get() == copy)
                invocation->owner_pin = std::move(_copy_operation);
            else
                invocation->owner_pin = owner;
        }
        if (_active_copy_operation.get() == copy)
            _active_copy_operation.reset();
        if (_copy_operation.get() == copy)
            _copy_operation.reset();
    }

    [[nodiscard]] pg_reply_awaiter<resultset>
    execute_copy(std::string sql, std::shared_ptr<CopyOperation> owner) {
        return pg_reply_awaiter<resultset>{[this, sql = std::move(sql),
                                            owner = std::move(owner)](pg_coro_complete<resultset> complete) mutable {
            // Neither holds the last share of the operation while its sink or its source lives: the awaiting frame has one.
            auto success  = own_callable{[this, owner, complete](Transaction &, resultset rs) {
                finish_copy(owner);
                complete(::qb::pg::Reply<resultset>::success(rs.deep_snapshot()));
            }};
            auto failure  = own_callable{[this, owner, complete](error::db_error const &err) {
                finish_copy(owner);
                complete(::qb::pg::Reply<resultset>::failure(copy_error(err)));
            }};
            using Command = ResultQuery<decltype(success), decltype(failure)>;
            auto command  = std::make_unique<Command>(this, std::move(sql), std::move(success), std::move(failure));
            owner->query  = command->next_query();
            // The connection's one COPY from here, no sooner: nothing before this may leave it reserved and throw. A push
            // that throws has taken its command back, unless it is in flight (Huly QB-1283).
            _copy_operation = owner;
            const ended_callables::call under{_ended};
            try {
                this->push_transaction(std::move(command));
            } catch (...) {
                if (_current_query != owner->query)
                    finish_copy(owner);
                throw;
            }
        }};
    }
    char _txn_status{'I'}; ///< Last ReadyForQuery transaction status: 'I' idle, 'T' in a block, 'E' failed block
    /// What the string being answered leaves to its ReadyForQuery's word: an ERROR answered the statement meant to end the
    /// block (whether it ran), or a later COMMIT or PREPARE TRANSACTION of it was answered by its tag (the block it ended,
    /// or one it chained: `_txn_status` still reads the block before it) (Huly QB-1283).
    enum class owed_word : std::uint8_t { none, end_error, committed, prepared };
    owed_word _owed = owed_word::none;
    /// The record of the block a unit of work opened, while that block is open (block_watch) (Huly QB-1283).
    std::shared_ptr<detail::block_watch> _block;

    /// Where the execution in flight stands with the re-preparation of its statement (Huly QB-114).
    enum class replan_phase : std::uint8_t {
        none,    ///< No re-preparation
        owed,    ///< The server refused it, its cached plan stale, outside a block: the next ReadyForQuery re-prepares
        parsing, ///< The Close + Parse + Describe of its statement is in flight
        resent   ///< Sent again after its statement was re-prepared: it is not retried twice
    };
    replan_phase         _replan{replan_phase::none};
    row_description_type _replan_columns{};        ///< The re-prepared statement's result columns
    bool                 _replan_columns_ok{true}; ///< false: their RowDescription was malformed
    bool                 _query_bound{false};      ///< The query in flight got its BindComplete: a stale plan raised after it is the caller's

public:
    /**
     * @brief Handles authentication messages from the server: `answer_authentication_()`, what it throws named in
     *        error()
     * @details A throw of the answer -- a SCRAM message it cannot read, a server nonce that does not extend the
     *          client's, PBKDF2 failing -- ends the link (the protocol marks itself invalid: the loss is `protocol`, and
     *          a run tries again); error() holds what failed through that loss, "the client could not answer the
     *          server's authentication: <what it threw>", never the loss's words alone (Huly QB-1283). A request
     *          once the startup is settled -- a hook running, a ready session -- is a protocol violation: the link
     *          ends (`protocol`), never answered, and nothing is refused over a session that would go on; that throw
     *          writes nothing, so error() reads the loss, `database disconnected`, as for bytes the protocol refuses.
     * @param msg Authentication message from the server
     */
    void
    on_authentication(message &msg) {
        if (!startup_pending_()) [[unlikely]]
            throw error::connection_error{"an authentication request once the startup was settled"};
        if (!_auth) [[unlikely]] // a link's messages are read only while it is installed
            throw error::connection_error{"an authentication request with no link installed"};
        if (_auth->ok) [[unlikely]] { // AuthenticationOk accepted: no request is answered after it (Huly QB-1286)
            QB_LOG_CRIT("[pgsql] An authentication request after AuthenticationOk");
            fail_startup_(error::connection_error{"an authentication request after AuthenticationOk: a protocol violation"});
            return;
        }
        try {
            answer_authentication_(msg);
        } catch (std::exception const &e) {
            own_error_(error::connection_error{std::string{"the client could not answer the server's authentication: "} + e.what()});
            throw;
        }
    }

    /**
     * @brief Answers an authentication message from the server
     *
     * Processes various authentication methods requested by the PostgreSQL server
     * and responds appropriately. Supports multiple authentication mechanisms:
     *
     * - OK: Authentication already successful
     * - Cleartext: Simple plaintext password authentication
     * - MD5: MD5 hash-based password authentication
     * - SCRAM-SHA-256: Modern challenge-response authentication
     *
     * For each authentication type, this method constructs and sends the
     * appropriate response message according to the PostgreSQL protocol and
     * authentication specifications. A method it does not implement -- Kerberos V5,
     * an SCM credential, GSSAPI, SSPI, a SASL mechanism other than SCRAM-SHA-256 --,
     * SCRAM-SHA-256-PLUS offered on a TLS link that gives no end-point hash, or offered
     * alone on a cleartext link, refuses the session: retrying cannot make it succeed (Huly QB-1283).
     *
     * @param msg Authentication message from the server
     */
    void
    answer_authentication_(message &msg) {
        integer auth_state(-1);
        // A request cut short names no method: a malformed message, which fails the attempt as any other (Huly QB-1378).
        if (!msg.read(auth_state)) [[unlikely]] {
            QB_LOG_CRIT("[pgsql] An authentication request cut short");
            fail_startup_(error::connection_error{"an authentication request cut short, its code missing: a protocol violation"});
            return;
        }
        // The options' verdict is read first, for every request and in every state: a method they forbid ends the run,
        // after an answered password and inside an exchange too. An AuthenticationSASL's method is the mechanisms it
        // names -- SCRAM when a SCRAM mechanism is offered (the one this client runs), OAuth when OAUTHBEARER is --, read
        // here, before anything else of it (Huly QB-1283, QB-1286).
        if (auto refusal = auth_request_refusal_(auth_state)) [[unlikely]] {
            QB_LOG_CRIT("[pgsql] " << refusal->what());
            refuse_startup_(*refusal); // before anything is answered: nothing secret has left (Huly QB-1283)
            return;
        }
        bool        offers_plus  = false;
        bool        offers       = false;
        bool        offers_oauth = false;
        std::string offered;
        if (auth_state == SCRAM_SHA256) {
            // AuthenticationSASL body: the NUL-terminated mechanism names the server offers, ended by an empty string --
            // named by a refusal in either build (Huly QB-1283).
            std::string mech;
            while (msg.read(mech) && !mech.empty()) {
                if (mech == "SCRAM-SHA-256-PLUS")
                    offers_plus = true;
                else if (mech == "SCRAM-SHA-256")
                    offers = true;
                else if (mech == "OAUTHBEARER")
                    offers_oauth = true;
                offered += (offered.empty() ? "" : ", ") + mech;
            }
            if (const std::uint8_t sasl = offers || offers_plus ? method_scram
                                          : offers_oauth        ? method_oauth
                                                                : 0;
                sasl != 0 && !(_auth_accepted & sasl)) [[unlikely]] {
                const auto why = not_allowed_(sasl);
                QB_LOG_CRIT("[pgsql] " << why.what());
                refuse_startup_(why);
                return;
            }
        }
        // Once this link has answered a password request (cleartext or MD5), the server answers AuthenticationOk or an
        // ErrorResponse (the protocol's own text): any other request there is a message it does not allow -- the attempt
        // fails, nothing more is sent (Huly QB-1286). One is legal, and libpq answers it: another cleartext request after a
        // cleartext one. PostgreSQL's PAM method asks once a prompt of the stack; the same peer reads the same password (Huly QB-1378).
        if (_auth->password_answered && auth_state != OK && !(auth_state == Cleartext && _auth->cleartext_answered)) [[unlikely]] {
            QB_LOG_CRIT("[pgsql] Authentication request " << auth_state << " after this link answered a password request");
            fail_startup_(error::connection_error{
                "an authentication request (code " + std::to_string(auth_state)
                + ") after this link answered a password request: a protocol violation"
            });
            return;
        }
        // Once this link's client-first has left, the exchange keeps the protocol's order: only its own continuation, its
        // final message, AuthenticationOk -- or a second AuthenticationSASL, refused by its own arm -- may follow. Any other
        // request there (a cleartext or an MD5 one) is a message the protocol does not allow at that point: the attempt
        // fails, nothing is sent (Huly QB-1286).
        if (_auth->state != auth_exchange::step::none && auth_state != OK && auth_state != SCRAM_SHA256
            && auth_state != SCRAM_SHA256_CLIENT_PROOF && auth_state != SCRAM_SHA256_SERVER_CHECK) [[unlikely]] {
            QB_LOG_CRIT("[pgsql] Authentication request " << auth_state << " during this link's SCRAM exchange");
            fail_startup_(error::connection_error{
                std::string{
                    auth_state == Cleartext     ? "an AuthenticationCleartextPassword"
                    : auth_state == MD5Password ? "an AuthenticationMD5Password"
                                                : "an authentication request"
                }
                + " (code " + std::to_string(auth_state) + ") during this link's SCRAM exchange (" + step_name_(_auth->state)
                + "): a protocol violation"
            });
            return;
        }

        QB_LOG_DEBUG("[pgsql] Handle auth_event");
        switch (auth_state) {
            case OK: {
                // SCRAM mutual auth: an exchange this link began must have FINISHED -- the server's signature verified
                // against the keys this exchange derived -- before AuthenticationOk is accepted (libpq: the handshake not
                // fully completed fails the connection).
                if (_auth->state != auth_exchange::step::none && _auth->state != auth_exchange::step::finished) {
                    QB_LOG_CRIT("[pgsql] AuthenticationOk without a verified SCRAM server signature — refusing (possible MITM/impersonation)");
                    refuse_startup_(error::connection_error{"AuthenticationOk without a verified SCRAM server signature"});
                    break;
                }
                QB_LOG_INFO("[pgsql] Authenticated with server");
                _session_live = true;
                _auth->ok     = true;
                // Apply keepalive settings if configured (P1-1)
                apply_keepalive_settings();
                begin_session_();
            } break;
            case Cleartext: {
                QB_LOG_INFO("[pgsql] Clear text authentication requested");
                // Sent as a text: no attempt can send one that holds a null byte (Huly QB-1284).
                if (const auto unsendable = message::null_byte_in(conn_opts_.password, "the password"); !unsendable.empty()) {
                    QB_LOG_CRIT("[pgsql] " << unsendable);
                    refuse_startup_(error::connection_error{unsendable});
                    break;
                }
                message pm(password_message_tag);
                pm.write(conn_opts_.password);

                send_message(pm);
                _auth->password_answered  = true;
                _auth->cleartext_answered = true;
            } break;
            case MD5Password: {
#ifndef QB_HAS_SSL
                // qb::crypto::md5 does not exist without OpenSSL.
                refuse_auth_without_ssl("MD5");
#else
                QB_LOG_INFO("[pgsql] MD5 authentication requested");
                // Read salt
                std::string salt;
                if (!msg.read(salt, 4)) { // no digest over what is there: libpq refuses it too (Huly QB-1378)
                    QB_LOG_CRIT("[pgsql] An AuthenticationMD5Password cut short");
                    fail_startup_(error::connection_error{"an AuthenticationMD5Password cut short, its salt missing: a protocol violation"});
                    break;
                }
                // Calculate hash
                std::string pwdhash =
                    qb::crypto::to_hex_string(qb::crypto::md5(conn_opts_.password + conn_opts_.user), qb::crypto::range_hex_lower);
                std::string md5digest =
                    std::string("md5") + qb::crypto::to_hex_string(qb::crypto::md5(pwdhash + salt), qb::crypto::range_hex_lower);
                // Construct and send message
                message pm(password_message_tag);
                pm.write(md5digest);

                send_message(pm);
                _auth->password_answered = true;
#endif // QB_HAS_SSL
            } break;
            case SCRAM_SHA256: {
                // One SASL exchange per link: a second AuthenticationSASL during one is never an exchange started over
                // (libpq's "duplicate SASL authentication request"). A message the protocol does not allow there, not a
                // verdict of authentication: it fails the attempt, and the run's policy decides (Huly QB-1286).
                if (_auth->state != auth_exchange::step::none) {
                    QB_LOG_CRIT("[pgsql] A second AuthenticationSASL on this link (" << step_name_(_auth->state) << ")");
                    fail_startup_(error::connection_error{
                        std::string{"a second AuthenticationSASL on this link (duplicate SASL authentication request; "}
                        + step_name_(_auth->state) + "): a protocol violation"
                    });
                    break;
                }
                // Its mechanisms were read, and the options' verdict on them given, before anything else (above).
                // An AuthenticationSASL that names no mechanism is malformed -- not a method this client cannot do: the
                // attempt fails, the run's policy decides (Huly QB-1286).
                if (offered.empty()) {
                    QB_LOG_CRIT("[pgsql] An AuthenticationSASL that names no mechanism");
                    fail_startup_(error::connection_error{"an AuthenticationSASL that names no mechanism: a protocol violation"});
                    break;
                }
                if (!offers && !offers_plus) {
                    // Another SASL mechanism alone (OAUTHBEARER, ...): retrying cannot make it succeed (Huly QB-1283)
                    QB_LOG_CRIT("[pgsql] Server offers SASL mechanism(s) " << offered << ", none of which this client implements");
                    refuse_startup_(error::connection_error{
                        "the server asks for SASL mechanism " + (offered.empty() ? std::string{"(none named)"} : offered)
                        + " authentication (code 10), which this client does not implement"
                    });
                    break;
                }
#ifndef QB_HAS_SSL
                // The client nonce needs a CSPRNG and the proof needs PBKDF2/HMAC —
                // neither exists without OpenSSL.
                refuse_auth_without_ssl(("SASL mechanism " + offered).c_str());
#else
                // SCRAM-SHA-256-PLUS offered on a link that is not TLS: refused, whatever else is offered -- libpq's rule (a
                // proxy may have stripped the encryption); 3.3.0 answered SCRAM-SHA-256 with `n,,`.
                if constexpr (!std::remove_cvref_t<typename QB_IO_::transport_io_type>::is_secure()) {
                    if (offers_plus) {
                        QB_LOG_CRIT("[pgsql] Server offers SCRAM-SHA-256-PLUS on a connection that is not TLS");
                        refuse_startup_(error::connection_error{
                            "the server offers SCRAM-SHA-256-PLUS on a connection that is not TLS: refused, whatever else it offers (a "
                            "proxy may have stripped the encryption)"
                        });
                        break;
                    }
                }
                // Negotiate channel binding (RFC 5802 §6 gs2-cbind-flag / RFC 5929):
                //   - cleartext link             -> "n,," (binding not applicable): the one link that says it; -PLUS
                //                                   offered there was refused above, whatever else was offered
                //   - TLS + server offers -PLUS  -> "p=tls-server-end-point,," + bind data
                //   - TLS + server lacks -PLUS   -> "y,," (we support it; the server then
                //                                   detects a MITM that stripped -PLUS)
                //   - TLS + -PLUS, no end-point  -> a refusal, SCRAM-SHA-256 offered beside it or not. Who
                //     hash                          decides that the hash is empty is the PEER -- no certificate,
                //                                   one whose signature has no digest of its own (Ed25519 mostly:
                //                                   PostgreSQL computes no hash either), one whose digest cannot be
                //                                   computed -- and by default the client does not verify that
                //                                   certificate: "n,," there let whoever answers the TLS handshake
                //                                   relay the exchange unbound (a server accepts "n"), and "y,," is
                //                                   what a server that offered -PLUS must fail (PostgreSQL: 28000).
                //                                   The client fails closed (Huly QB-1283)
                using transport_sock = std::remove_cvref_t<typename QB_IO_::transport_io_type>;
                // channel_binding=disable: never bind -- SCRAM-SHA-256 and `n,,`, a server that offers -PLUS alone refused
                // (libpq's way to a server whose certificate gives no end-point hash) (Huly QB-1283).
                if (_binding == binding_mode::disable && !offers) {
                    QB_LOG_CRIT("[pgsql] channel_binding=disable, and the server offers SCRAM-SHA-256-PLUS alone");
                    refuse_startup_(
                        error::connection_error{"channel_binding=disable: the server offers only " + offered + ", which binds the channel"});
                    break;
                }
                if constexpr (transport_sock::is_secure()) {
                    if (offers_plus && _binding != binding_mode::disable) {
                        _auth->binding_data = this->transport().tls_server_end_point();
                        if (_auth->binding_data.empty()) {
                            QB_LOG_CRIT("[pgsql] Server offers SCRAM-SHA-256-PLUS, and this TLS link gives no end-point hash to bind with");
                            if (_binding == binding_mode::require) {
                                refuse_startup_(error::connection_error{
                                    "channel_binding=require: the server offers SCRAM-SHA-256-PLUS, which needs the TLS end-point hash, "
                                    "and this link gives none"
                                });
                                break;
                            }
                            refuse_startup_(error::connection_error{
                                "the server offers SCRAM-SHA-256-PLUS, which needs the TLS end-point hash, and this link gives none: no "
                                "server certificate, a certificate whose signature has no digest of its own (Ed25519 is the common "
                                "case), or one whose digest cannot be computed"
                            });
                            break;
                        }
                    }
                }
                if (_binding == binding_mode::require && _auth->binding_data.empty()) {
                    QB_LOG_CRIT("[pgsql] channel_binding=require, and the server offers no SCRAM-SHA-256-PLUS: " << offered);
                    refuse_startup_(error::connection_error{
                        "channel_binding=require: the server offers " + offered
                        + ", and the session needs SCRAM-SHA-256-PLUS with a channel binding"
                    });
                    break;
                }
                // No password configured: the server's signature would prove that it knows the empty one, as any peer does.
                // libpq stops there too, and PostgreSQL stores no empty password: no attempt can succeed (Huly QB-1378).
                if (conn_opts_.password.empty()) {
                    QB_LOG_CRIT("[pgsql] The server asks for SCRAM-SHA-256, and no password is configured");
                    refuse_startup_(error::connection_error{"the server asks for SCRAM-SHA-256 authentication, and no password is configured"});
                    break;
                }
                QB_LOG_INFO("[pgsql] SCRAM-SHA-256 authentication requested");

                std::string selected_mechanism = "SCRAM-SHA-256";
                if constexpr (transport_sock::is_secure()) {
                    if (!_auth->binding_data.empty()) {
                        selected_mechanism = "SCRAM-SHA-256-PLUS";
                        _auth->gs2_header  = "p=tls-server-end-point,,";
                    } else if (_binding == binding_mode::disable) {
                        _auth->gs2_header = "n,,"; // channel_binding=disable: the client does not support binding
                    } else {
                        _auth->gs2_header = "y,,"; // the server offered no -PLUS: offered and unbindable, it was refused above
                    }
                } else {
                    _auth->gs2_header = "n,,";
                }
                _auth->mechanism = selected_mechanism;

                message pm(password_message_tag);
                // SECURITY: the SCRAM client nonce is an anti-replay/freshness value and
                // MUST come from a CSPRNG (OpenSSL RAND_bytes), not the non-cryptographic
                // mt19937 behind generate_random_string.
                _auth->nonce    = qb::crypto::generate_secure_random_string(32, qb::crypto::range_hex_lower);
                const auto data = _auth->gs2_header + "n=" + scram_escape_saslname(conn_opts_.user) + ",r=" + _auth->nonce;
                pm.write(selected_mechanism);
                pm.write(static_cast<qb::pg::integer>(data.size()));
                pm.write_sv(data);
                send_message(pm);
                _auth->state = auth_exchange::step::client_first_sent;
#endif // QB_HAS_SSL
            } break;
            case SCRAM_SHA256_CLIENT_PROOF: {
#ifndef QB_HAS_SSL
                // Unreachable against a well-behaved server (we refused the SASL start
                // above), but a hostile/buggy peer can still send it unsolicited.
                refuse_auth_without_ssl("SCRAM-SHA-256");
#else
                // Only after this link's client-first: a continuation with no exchange of this link waiting for it is never
                // answered with a proof (libpq: "AUTH_REQ_SASL_CONT without AUTH_REQ_SASL"). A message the protocol does
                // not allow there, not a verdict of authentication: it fails the attempt (Huly QB-1286).
                if (_auth->state != auth_exchange::step::client_first_sent) {
                    QB_LOG_CRIT("[pgsql] AuthenticationSASLContinue out of its state (" << step_name_(_auth->state) << ")");
                    fail_startup_(error::connection_error{
                        std::string{"AuthenticationSASLContinue with no SCRAM client-first of this link waiting for it ("}
                        + step_name_(_auth->state) + "): a protocol violation"
                    });
                    break;
                }
                QB_LOG_INFO("[pgsql] SCRAM-SHA-256 authentication client proof check");
                std::string data;
                msg.read(data);
                // RFC 5802's grammar, exactly, before anything is computed or sent (scram_read_server_first).
                const auto first = scram_read_server_first(data);

                // SCRAM inputs
                const std::string clientNonce = _auth->nonce; // Nonce generated by client
                const std::string username    = conn_opts_.user;
                const std::string password    = conn_opts_.password;
                const std::string serverNonce = first.nonce; // Combined nonce (client + server)

                // SECURITY (RFC 5802 §5.1): the server's combined nonce must begin with
                // the exact client nonce we sent and extend it. Reject otherwise — a
                // mismatched nonce means the peer is not faithfully continuing OUR
                // exchange (MITM / replay / buggy server). Check before deriving any proof.
                if (!scram_server_nonce_extends_client(clientNonce, serverNonce)) {
                    throw error::connection_error("SCRAM: server nonce does not extend the client nonce");
                }

                // The iteration count, bound-checked by the reader. SECURITY: the count is
                // server-controlled and feeds PBKDF2 SYNCHRONOUSLY on the I/O event-loop
                // thread, so an unbounded value is a DoS (see scram_validate_iteration_count
                // / kMaxScramIterations).
                const int iteration = first.iterations;

                // Client-first-message-bare — MUST match the bytes sent in the SASL
                // client-first (same saslname escaping of the username).
                std::string        client_first_message_bare = "n=" + scram_escape_saslname(username) + ",r=" + clientNonce;
                std::string const &server_first_message      = data; // as received: the AuthMessage the server computes
                // c = base64( gs2-header-bytes || channel-binding-data ). Unbound -> the
                // data is empty so this is base64("n,,")="biws" or base64("y,,"); with
                // tls-server-end-point the server-certificate hash is appended (binds the
                // SCRAM proof to this exact TLS channel).
                std::string cbind_input = _auth->gs2_header;
                cbind_input.append(reinterpret_cast<const char *>(_auth->binding_data.data()), _auth->binding_data.size());
                const std::string channel_binding_b64 =
                    qb::crypto::base64_encode(reinterpret_cast<const unsigned char *>(cbind_input.data()), cbind_input.size());
                std::string client_final_message_without_proof = "c=" + channel_binding_b64 + ",r=" + serverNonce;
                _auth->auth_message = client_first_message_bare + "," + server_first_message + "," + client_final_message_without_proof;
                // Compute SaltedPassword using PBKDF2-HMAC-SHA256
                std::vector<unsigned char> const &salt = first.salt;
                std::vector<unsigned char>        saltedPassword(32); // 32 bytes for SHA256
                if (PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()), salt.data(), static_cast<int>(salt.size()),
                                      iteration, EVP_sha256(), 32, saltedPassword.data())
                    != 1) {
                    throw std::runtime_error("error during PBKDF2 computing");
                }
                // Compute clientKey: HMAC(saltedPassword, "Client Key")
                std::vector<unsigned char> clientKey = qb::crypto::hmac_sha256(saltedPassword, "Client Key");
                // Compute storedKey: SHA256(clientKey)
                std::vector<unsigned char> storedKey = qb::crypto::sha256(clientKey);
                // Compute clientSignature: HMAC(storedKey, authMessage)
                std::vector<unsigned char> clientSignature = qb::crypto::hmac_sha256(storedKey, _auth->auth_message);
                // Compute clientProof: XOR(clientKey, clientSignature)
                std::vector<unsigned char> clientProof = qb::crypto::xor_bytes(clientKey, clientSignature);
                // Encode clientProof in base64
                std::string clientProofBase64 = qb::crypto::base64_encode(clientProof.data(), clientProof.size());
                // Construction of final message to send
                std::string client_final_message = client_final_message_without_proof + ",p=" + clientProofBase64;

                message pm(password_message_tag);
                pm.write_sv(client_final_message);
                send_message(pm);
                _auth->salted_password = std::move(saltedPassword);
                _auth->state           = auth_exchange::step::proof_sent;
#endif // QB_HAS_SSL
            } break;
            case SCRAM_SHA256_SERVER_CHECK: {
#ifndef QB_HAS_SSL
                refuse_auth_without_ssl("SCRAM-SHA-256");
#else
                // Only after this link's proof (libpq reads a final message only in that state): a final message on a link
                // whose exchange sent no proof is refused, whatever signature it carries (Huly QB-1286).
                // A second final message after one that VERIFIED: the server proved the password, so no verdict of
                // authentication, but a message the protocol does not allow there: it fails the attempt (Huly QB-1286).
                if (_auth->state == auth_exchange::step::finished) {
                    QB_LOG_CRIT("[pgsql] A second AuthenticationSASLFinal after this link's exchange finished");
                    fail_startup_(error::connection_error{
                        "a second AuthenticationSASLFinal after this link's exchange finished (its signature verified): a protocol "
                        "violation"
                    });
                    break;
                }
                if (_auth->state != auth_exchange::step::proof_sent) {
                    QB_LOG_CRIT("[pgsql] AuthenticationSASLFinal out of its state (" << step_name_(_auth->state) << ")");
                    refuse_startup_(error::connection_error{
                        std::string{"AuthenticationSASLFinal before this link's SCRAM proof ("} + step_name_(_auth->state) + "): refused"
                    });
                    break;
                }
                try {
                    std::string serverFinalMessage;

                    msg.read(serverFinalMessage);
                    // RFC 5802's server-final-message: `e=` the server's error, or `v=` its signature (extensions after a
                    // comma) -- nothing else (Huly QB-1286).
                    if (serverFinalMessage.rfind("e=", 0) == 0)
                        throw std::runtime_error("the server's final message is an error: " + serverFinalMessage.substr(2));
                    if (serverFinalMessage.rfind("v=", 0) != 0)
                        throw std::runtime_error("server final message does not contain a signature");
                    std::string receivedServerSignatureBase64 = serverFinalMessage.substr(2, serverFinalMessage.find(',') - 2);
                    // No key derived, no verification: the client's own rule, whatever OpenSSL does with an empty key.
                    if (_auth->salted_password.empty() || _auth->auth_message.empty())
                        throw std::runtime_error("this exchange derived no key to verify it with");
                    // Compute the ServerKey: HMAC(saltedPassword, "Server Key")
                    std::vector<unsigned char> serverKey = qb::crypto::hmac_sha256(_auth->salted_password, "Server Key");
                    // Compute the ServerSignature: HMAC(serverKey, authMessage)
                    std::vector<unsigned char> computedServerSignature = qb::crypto::hmac_sha256(serverKey, _auth->auth_message);
                    // Constant-time compare of the raw 32-byte HMAC values (base64-decode the
                    // received `v=`) rather than the base64 strings, whose operator!= short-circuits.
                    // This value is the SCRAM mutual-auth linchpin, so it must not leak via timing.
                    std::vector<unsigned char> receivedServerSignature = qb::crypto::base64_decode(receivedServerSignatureBase64);
                    if (!qb::crypto::constant_time_compare(computedServerSignature, receivedServerSignature)) {
                        throw std::runtime_error("server signature does not match. Authentication failed");
                    }
                    _auth->finish(); // mutual auth satisfied: AuthenticationOk may now be accepted
                    QB_LOG_INFO("[pgsql] SCRAM-SHA-256 Authentication successful: server "
                                "signature verified");
                    break;
                } catch (std::bad_alloc const &) {
                    // No word on the server: what the client lacked the memory to compute ends this attempt, no run of them.
                    throw;
                } catch (std::exception &ex) {
                    QB_LOG_CRIT("[pgsql] SCRAM-SHA-256 Failed verifying server signature: " << ex.what());
                    refuse_startup_(error::connection_error{std::string("SCRAM-SHA-256 server signature: ") + ex.what()});
                }
#endif // QB_HAS_SSL
            } break;
            default: {
                // Kerberos V5, an SCM credential, GSSAPI, SSPI, or a code this client does not know: retrying cannot make
                // it succeed -- a refusal, terminal, as a build without OpenSSL asked for SCRAM is (Huly QB-1283)
                QB_LOG_CRIT("[pgsql] Unsupported authentication scheme " << auth_state << " requested by server");
                refuse_startup_(error::connection_error{
                    "the server asks for " + std::string{auth_method_name_(auth_state)} + " authentication (code " + std::to_string(auth_state)
                    + "), which this client does not implement"
                });
            } break;
        }
    }

    /// The name of an authentication request this client does not implement (`answer_authentication_`'s default).
    [[nodiscard]] static char const *
    auth_method_name_(integer code) noexcept {
        switch (code) {
            case KerberosV5:
                return "Kerberos V5";
            case SCMCredential:
                return "SCM credential";
            case GSS:
                return "GSSAPI";
            case GSSContinue:
                return "GSSAPI or SSPI continuation";
            case SSPI:
                return "SSPI";
            default:
                return "an unknown";
        }
    }

    // Bring the base semantic hook Transaction::on_command_complete(const std::string&) into scope so this protocol-level
    // overload (message&) does not hide it (-Woverloaded-virtual). The two are intentionally distinct: this one parses the
    // wire message and forwards the parsed tag to the Transaction hook via _current_command.
    using Transaction::on_command_complete;

    /// How a statement ends the transaction block, read from its text as PostgreSQL's scanner reads it (sql_scan): the first
    /// statement of a simple query, or a prepared statement executed (its SQL read from the statement cache) (QB-1283).
    using txn_end = detail::txn_end;
    [[nodiscard]] static txn_end
    ends_transaction_(ISqlQuery const &query) {
        const auto info = query.describe(); // a simple query of the library's own words is read without a parse
        if (info.kind == query_kind::commit || (info.kind == query_kind::simple && is_tag_(info.sql, "COMMIT")))
            return txn_end::commit;
        if (info.kind == query_kind::rollback || (info.kind == query_kind::simple && is_tag_(info.sql, "ROLLBACK")))
            return txn_end::rollback;
        if (info.kind != query_kind::simple && info.kind != query_kind::execute)
            return txn_end::none;
        return first_statement_end(info.sql);
    }
    /// What a string about to leave is read with, as the session reports it: standard_conforming_strings, the client encoding.
    [[nodiscard]] detail::scan_settings
    scan_settings_() const noexcept {
        return {_settings.scs.value_or(true), _settings.encoding.value_or(detail::scan_encoding::ascii_safe)};
    }
    /// The two as the session had reported them when the query in flight was sent.
    [[nodiscard]] detail::reported_settings
    settings_in_flight_() const noexcept {
        return _settings_kept ? _settings_sent : _settings;
    }
    static constexpr std::string_view scs_name_ = "standard_conforming_strings", encoding_name_ = "client_encoding";

private:
    /// A session's end leaves a word of its plain blocks: one open at the end, or a string in flight, sent outside any block,
    /// that may have committed one it began. That one leaves nothing to the next COMMIT, but a unit whose body sent it
    /// answers for it.
    [[nodiscard]] bool
    leaves_a_word_(ends_found found) const noexcept {
        return found.open != plain_end::none
               || (found.in_flight != plain_end::none && _current_query != nullptr && sent_in_() == block_before::none);
    }
    /// That word (`ended` sessions counted): the trace, and its units' record (liveness). A string that leaves no block open
    /// ends the trace of an earlier session's: a statement of it that ends a block comes behind its own BEGIN, or it had been
    /// refused.
    QB_NOINLINE QB_COLD void
    lose_plain_block_(std::uint64_t ended, ends_found found) {
        _lost_block = found.open != plain_end::none ? ended : 0;
        _lost_how   = found.open;
        _alive.end_session_(ended, told_to_units_(found));
    }
    /// What a unit whose body opened that block reads of it: the end the string in flight carried too -- a unit answers for
    /// its whole body (`COMMIT; BEGIN; ...`, the unit's own block committed by it).
    [[nodiscard]] static plain_end
    told_to_units_(ends_found found) noexcept {
        return std::max(found.open, found.in_flight);
    }
    /// What the query in flight is told when its session ends: `loss`, or, a block's end it carried -- a COMMIT, END or PREPARE
    /// TRANSACTION that may have ended something, sent and not answered (note_session_end_()) --, its outcome unknown.
    [[nodiscard]] error::db_error
    loss_of_query_in_flight_(error::db_error loss) const {
        return _in_flight_end == plain_end::none ? loss : pg_end_in_doubt_error(loss.what(), _in_flight_end);
    }
    /// The query in flight read (string_ends_found()).
    [[nodiscard]] ends_found
    ends_of_query_in_flight_(block_before before, bool rolled_back = false) const {
        return string_ends_found(*_current_query, before, any_second_byte_(), settings_in_flight_(), rolled_back);
    }
    /// The block open now, and the one the query in flight was sent in: the same until its answer ends or opens one.
    [[nodiscard]] block_before
    block_now_() const noexcept {
        return _block != nullptr ? block_before::watched : _txn_status != 'I' ? block_before::plain : block_before::none;
    }
    [[nodiscard]] block_before
    sent_in_() const noexcept {
        return _block_kept ? _block_sent : block_now_();
    }
    /// Before a tag of its answer ends or opens a block.
    void
    keep_sent_in_() noexcept {
        if (!std::exchange(_block_kept, true))
            _block_sent = block_now_();
    }
    /// A server in EUC_TW or MULE_INTERNAL takes any second byte in a character of BIG5 (cuts_otherwise()).
    [[nodiscard]] bool
    any_second_byte_() const {
        for (auto const &[key, value] : server_params_)
            if (key == "server_encoding")
                return value == "EUC_TW" || value == "MULE_INTERNAL";
        return false;
    }
    /// The destruction ends a live session: what it leaves of a plain block is told to its units, which read their record
    /// after it (liveness); a watched block is let go so. Nothing else is told; an allocation failure tells nothing.
    void
    end_session_by_destruction_() noexcept {
        ends_found found;
        try {
            if (_session_live)
                found = ends_at_session_end_();
            if (leaves_a_word_(found))
                _alive.end_session_(_session_ends + 1, told_to_units_(found), true);
        } catch (...) {
        }
        let_go_block_(found.in_flight);
    }
    /// What the statement at its turn does with the trace of a plain block lost: it goes out as any other; its message has
    /// left, sent here; it is refused, and told.
    enum class lost_turn : std::uint8_t { goes_on, sent, refused };
    /// A statement about to be sent while the trace is armed (process_query()'s one test): read statement by statement, one
    /// that ends a block before any BEGIN of its string ends nothing of the lost one -- the session is idle (the BEGIN tag's
    /// clearing) -- and is refused, never sent, once: pg_block_lost_error() (its end never left), pg_end_in_doubt_error()
    /// (it left, unanswered); recorded on its node, then counted and told, contained. A ROLLBACK goes out only if nothing was
    /// committed. Either ends the trace, once told or sent: what throws first -- the refusal's text, the ROLLBACK's message
    /// -- leaves it armed, and the statement to the call that queued it (Huly QB-1283).
    QB_NOINLINE QB_COLD lost_turn
    end_lost_block_() {
        if (!_session_live)
            return lost_turn::goes_on;
        const auto end = string_ends_first(*_current_query, scan_settings_());
        if (end == txn_end::none)
            return lost_turn::goes_on;
        const plain_end how = _lost_how;
        if ((end == txn_end::rollback || end == txn_end::rollback_chain) && how == plain_end::lost) {
            const auto msg = _current_query->get(); // nothing of that block was committed: what its ROLLBACK says is so
            _query_sent_at = clock_now();
            _query_sent    = true;
            _lost_how      = plain_end::none;
            _lost_block    = 0;
            send_message(msg);
            return lost_turn::sent;
        }
        const error::db_error why =
            how == plain_end::lost ? error::db_error{pg_block_lost_error()} : pg_end_in_doubt_error("query rejected", how);
        _current_command->query_failed(why); // recorded before its callback runs, as a statement's failure is
        _lost_how   = plain_end::none;
        _lost_block = 0;
        ++_completion_callback_depth;
        auto callback_guard    = qb::scope_guard([this] { finish_query_callback(); });
        auto refused           = _current_command->pop_query();
        _current_query         = nullptr;
        _active_copy_operation = nullptr;
        _refusals.on_drained_query(*refused, why); // a completed query that never left the client
        try {
            refused->on_error(why);
        } catch (...) {
        }
        return lost_turn::refused;
    }

public:
    /// A CommandComplete's tag is `word`: its size, then its bytes, inline (std::string's == with a C string: calls).
    template <std::size_t N>
    [[nodiscard]] static bool
    is_tag_(std::string_view tag, char const (&word)[N]) noexcept {
        return tag.size() == N - 1 && std::char_traits<char>::compare(tag.data(), word, N - 1) == 0;
    }
    /// Handles a CommandComplete: the tag read (is_tag_()), then what it writes of the session.
    void
    on_command_complete(message &msg) {
        command_complete cmpl;
        msg.read(cmpl.command_tag);
        QB_LOG_DEBUG("[pgsql] Command complete (" << cmpl.command_tag << ")");
        // What a tag writes of the session -- its transaction status, the mark of its last block, a raw LISTEN -- is written
        // while the session is live only, as the ReadyForQuery's status is. Unreachable here: a start-up admits only its
        // own messages (a tag before the first ReadyForQuery fails the attempt before any handler), and a session's end
        // drops what follows it. Kept so that these two writers hold their own precondition, whoever calls them (Huly
        // QB-1283, QB-1286).
        if (_session_live && is_tag_(cmpl.command_tag, "LISTEN")) [[unlikely]]
            _raw_listen_seen = true; // cleared by listen()'s own completion, before ReadyForQuery reads it
        // Only a query's FIRST CommandComplete can be that of the statement it begins with: a later statement of the same
        // string answers for itself. A statement that RAN and ended the block -- the first of its string
        // -- ends it here, not one message late; a COMMIT, END or PREPARE TRANSACTION answered ROLLBACK -- the transaction
        // had failed and PostgreSQL rolled it back -- is a failure, never a success (pgx's ErrTxCommitRollback, pgjdbc's
        // raiseExceptionOnSilentRollback). BEGIN and START TRANSACTION start one (Huly QB-1283).
        const bool first_tag = std::exchange(_first_tag, false);
        const bool begins    = is_tag_(cmpl.command_tag, "BEGIN") || is_tag_(cmpl.command_tag, "START TRANSACTION");
        if (begins) [[unlikely]]
            keep_sent_in_();
        if (_block) [[unlikely]]
            block_tag_(cmpl.command_tag);
        if (_session_live && begins) [[unlikely]] {
            if (_current_command)
                _current_command->hook_on_block_begin(hook_key{});
            _txn_status      = 'T';
            _last_txn_failed = false;
            _owed            = owed_word::none; // the block open now is this one, whatever its string ended before it
            _lost_block      = 0; // invariant: while the trace is armed no block is open -- a block opens on a BEGIN answered here
        } else if (!first_tag) {
            // A later statement of its string: a COMMIT or a PREPARE TRANSACTION there can only have ended the block a
            // stream holds the count of -- outside a block nobody holds one. A ROLLBACK's tag is ROLLBACK TO SAVEPOINT's
            // too: the one end not seen here ("...; ROLLBACK; BEGIN ..."), its ReadyForQuery reading T (Huly QB-1283).
            const bool commit = is_tag_(cmpl.command_tag, "COMMIT");
            if (commit || is_tag_(cmpl.command_tag, "PREPARE TRANSACTION")) [[unlikely]] {
                ++_block_ends;
                _owed = commit ? owed_word::committed : owed_word::prepared;
                if (_ends_answered) // what the string ended after it
                    _ends_answered->in_flight =
                        std::max(_ends_answered->in_flight, commit ? plain_end::commit_in_doubt : plain_end::prepare_in_doubt);
            }
        } else if (_current_query
                   && (is_tag_(cmpl.command_tag, "ROLLBACK") || is_tag_(cmpl.command_tag, "COMMIT")
                       || is_tag_(cmpl.command_tag, "PREPARE TRANSACTION"))) [[unlikely]] {
            const auto end = ends_transaction_(*_current_query);
            if (end != txn_end::none) {
                keep_sent_in_();
                ++_block_ends; // AND CHAIN too: the block ends, another begins (its cursors go with it)
                _txn_status = end == txn_end::commit_chain || end == txn_end::rollback_chain ? 'T' : 'I';
                if (_block && _txn_status == 'T' && _block->chained == detail::block_watch::end_type::none)
                    _block->chained = _block->noted; // by the tag: a COMMIT answered ROLLBACK undid the block (Huly QB-1284)
                _last_txn_failed = is_tag_(cmpl.command_tag, "ROLLBACK") && end != txn_end::rollback && end != txn_end::rollback_chain;
                if (_last_txn_failed) {
                    if (_session_live) // the string is told here, and the server goes on with it: what the rest of it leaves
                        _ends_answered = ends_of_query_in_flight_(_block_sent, true);
                    on_error_query(error::db_error{
                        end == txn_end::prepare ? "PREPARE TRANSACTION answered ROLLBACK: the transaction had failed, and PostgreSQL "
                                                  "rolled it back -- nothing of it was prepared"
                                                : "COMMIT answered ROLLBACK: the transaction had failed, and PostgreSQL rolled it back -- "
                                                  "nothing of it was committed",
                        "ERROR",
                        "25P02",
                        {}
                    });
                    return;
                }
            }
        }
        if (_current_command)
            _current_command->on_command_complete(cmpl.command_tag);
    }

    /**
     * @brief Handles backend key data messages
     *
     * @param msg Backend key data message
     */
    void
    on_backend_key_data(message &msg) {
        msg.read(serverPid_);
        msg.read(serverSecret_);
        QB_LOG_DEBUG("[pgsql] Received backend key data");
    }

    /**
     * @brief Handles error response messages
     *
     * @param msg Error response message
     */
    void
    on_error_response(message &msg) {
        notice_message notice;
        msg.read(notice);

        QB_LOG_WARN("[pgsql] Error " << notice);
        // One record of the server's fields. The public strings are copies, never required to pass it on (Huly QB-1284).
        error::query_error err(
            std::make_shared<const ::qb::pg::server_error_fields>(std::move(static_cast<::qb::pg::server_error_fields &>(notice))));

        if (startup_pending_()) [[unlikely]] {
            on_startup_error_(err);
            return;
        }
        if (_session_live && is_fatal_(err)) [[unlikely]] {
            _server_failed = true; // the backend exits after it: it ends the session, its link's loss keeps it (QB-1283)
            _server_error  = copy_error(err);
            _ends_answered = ends_at_session_end_(); // its answer takes the string: what that string leaves of a block is read here
        }
        if (is_stale_cached_plan(err)) [[unlikely]] {
            try {
                if (keep_for_replan_())
                    return;
            } catch (std::bad_alloc const &) {
                // A cache lookup cannot cost the statement its server error (Huly QB-1284).
            }
        }
        // PostgreSQL's own rule: an ERROR inside a transaction block fails it. An ERROR that answers a statement which
        // would end the block (COMMIT, END, ROLLBACK, ABORT, PREPARE TRANSACTION) is not guessed: one that ran ended the
        // block, rolled back (a deferred constraint: Z:I), one that did not run left it open and failed (a syntax error:
        // Z:E) -- the status stays as it was until the ReadyForQuery says which (Huly QB-1283).
        if (_block) [[unlikely]]
            _block->error = copy_error(err);
        if (_session_live && _txn_status == 'T' && _current_query) [[unlikely]] {
            if (_first_tag && ends_transaction_(*_current_query) != txn_end::none)
                _owed = owed_word::end_error;
            else
                _txn_status = 'E';
        }
        on_error_query(err);
    }

    /// FATAL or PANIC: the backend ends the session after this error (its non-localized severity when the server sent one).
    [[nodiscard]] static bool
    is_fatal_(error::db_error const &err) noexcept {
        const std::string_view severity = err.severity_nonlocalized().empty() ? std::string_view{err.severity} : err.severity_nonlocalized();
        return severity == "FATAL" || severity == "PANIC";
    }

    /**
     * @brief SQLSTATE 0A000 from the server's plan cache: the result columns of the statement changed
     *        since it was prepared -- an ALTER TABLE, a `SELECT *` over a table that gained a column
     *        (Huly QB-114)
     * @details The routine field names it: the message is localized, and 0A000 is any feature the
     *          server does not support.
     */
    [[nodiscard]] static bool
    is_stale_cached_plan(error::db_error const &err) noexcept {
        return err.sqlstate == ::qb::pg::sqlstate::feature_not_supported && err.routine() == "RevalidateCachedQuery";
    }

    /**
     * @brief The execution in flight was refused because its statement's cached plan went stale
     *        (Huly QB-114): the statement is marked, so its next execution re-prepares it first
     * @details Only a refused Bind is the statement's own stale plan: the server sends BindComplete
     *          once that plan is valid, so a 0A000 after it was raised by the execution -- a function
     *          that EXECUTEs a SQL-level prepared statement, with or without rows before it. That one
     *          is the caller's error: the statement is not marked, and the execution, which may have
     *          done things a transaction does not undo, is not replayed. A refused Bind is kept, and
     *          retried once its statement is prepared again, when it ran outside a transaction block and
     *          was not already retried: the server refused it at Bind, before executing it, and the implicit
     *          transaction it ran in ended with the error. In a block the error is the caller's: the
     *          block is aborted, and a retry would only fail with 25P02 (in_failed_sql_transaction).
     * @return true when the execution is kept for its retry, its error unreported
     */
    QB_NOINLINE QB_COLD bool
    keep_for_replan_() {
        if (!_current_query)
            return false;
        const auto name = _current_query->hook_prepared_statement(hook_key{});
        if (name.empty() || _query_bound)
            return false;
        storage_.mark_stale(name);
        if (_replan != replan_phase::none || _txn_status != 'I' || !storage_.is_stale(name))
            return false;
        _replan = replan_phase::owed;
        return true;
    }

    /**
     * @brief The query about to be sent binds a statement marked stale (Huly QB-114): its
     *        re-preparation goes first, and the ReadyForQuery that answers it sends the execution
     * @details Not in a failed block (`'E'`): the server would refuse the Parse with 25P02 as it
     *          refuses the Bind, so the Bind goes as it is and the statement stays marked for the
     *          first execution after the ROLLBACK.
     * @return true when the re-preparation was sent in the execution's place
     */
    QB_NOINLINE QB_COLD bool
    reprepare_before_execute_() {
        const auto name = _current_query->hook_prepared_statement(hook_key{});
        if (name.empty() || _txn_status == 'E' || !storage_.is_stale(name))
            return false;
        _query_sent_at = clock_now();
        send_reprepare_(*storage_.find(name));
        _query_sent = true;
        return true;
    }

    /// Close + Parse + Describe + Sync of a stale statement, counted in `stats().prepared_replans`.
    void
    send_reprepare_(PreparedQuery const &statement) {
        QB_LOG_DEBUG("[pgsql] Re-prepare \"" << statement.name << "\": its cached plan is stale");
        const auto msg = reprepare_statement(storage_, statement); // may throw: nothing is marked before it is made
        _replan        = replan_phase::parsing;
        _replan_columns.clear();
        _replan_columns_ok = true;
        ++_stats.prepared_replans;
        send_message(msg);
    }

    /**
     * @brief The ReadyForQuery that ends a step of a re-preparation (Huly QB-114)
     * @details After the refused execution, the Close + Parse + Describe of its statement leaves. After
     *          that, the statement's new result columns are recorded -- the Bind takes its result formats
     *          from them -- and the execution is sent again. A statement evicted meanwhile
     *          (`prepared_cache_capacity()`), or a malformed RowDescription, fails the execution.
     * @param msg The ReadyForQuery
     */
    QB_NOINLINE QB_COLD void
    continue_replan_(message &msg) {
        char stat(0);
        msg.read(stat);
        if (_txn_status != 'I' && stat == 'I') [[unlikely]]
            ++_block_ends; // a block ended that no tag counted (Huly QB-1283)
        if (stat == 'I' || stat == 'T' || stat == 'E')
            _txn_status = stat;
        if (std::exchange(_owed, owed_word::none) == owed_word::end_error && stat == 'I')
            _last_txn_failed = true;
        if (_block) [[unlikely]]
            block_ready_(stat);
        PreparedQuery const *const statement = storage_.find(_current_query->hook_prepared_statement(hook_key{}));
        const char                *failure   = nullptr;
        if (!statement)
            failure = "the prepared statement was evicted while it was re-prepared";
        else if (_replan == replan_phase::owed) {
            send_reprepare_(*statement);
            return;
        } else if (!_replan_columns_ok)
            failure = "malformed RowDescription while re-preparing a statement";
        if (failure) {
            on_error_query(error::client_error{failure});
            if (_session_live && !process_query(_current_command) && _session_live)
                _ready_for_query = true;
            return;
        }
        storage_.refresh(statement->name, std::move(_replan_columns));
        _replan = replan_phase::resent;
        send_message(_current_query->get());
    }

    /**
     * @brief The server answered the StartupMessage with an error (Huly QB-111).
     * @details SQLSTATE class 28 (invalid authorization: a wrong password, a role that may not log in, a
     *          pg_hba rejection) and 3D000 (the database does not exist) refuse the session: no run retries
     *          them. Anything else -- 57P03 (the server is starting up), 53300 (too many connections), ... --
     *          fails this attempt only; the server closes the link after a startup error either way.
     */
    QB_NOINLINE QB_COLD void
    on_startup_error_(error::db_error const &err) {
        own_error_(copy_error(err));
        _server_failed = true; // the server closes the link after it: its loss keeps this error (QB-1283)
        _server_error  = copy_error(err);
        if (err.code.size() == 5 && (err.code.starts_with("28") || err.code == "3D000")) {
            refuse_startup_(err);
            return;
        }
        _startup->settle(startup_outcome::failed);
    }

    /**
     * @brief Handles parameter status messages
     *
     * @param msg Parameter status message
     */
    void
    on_parameter_status(message &msg) {
        std::string key;
        std::string value;

        msg.read(key);
        msg.read(value);

        QB_LOG_DEBUG("[pgsql] Received parameter " << key << "=" << value);

        // Server-reported ParameterStatus values are cached for the accessors
        // (parameter_status() / server_version()) but kept SEPARATE from the
        // client-supplied startup options: many of them (notably "server_version")
        // are read-only GUC_REPORT parameters that PostgreSQL rejects with SQLSTATE
        // 55P02 ("parameter ... cannot be changed") if sent back in a StartupMessage.
        // Echoing them on reconnect (see create_startup_message) used to abort the
        // re-handshake right after authentication.
        if (key == scs_name_ || key == encoding_name_) {
            if (_query_sent && !_settings_kept) { // the string in flight was sent, and is read, with the value before
                _settings_sent = _settings;
                _settings_kept = true;
            }
            if (key == scs_name_)
                _settings.scs = value != "off";
            else
                _settings.encoding = detail::scan_encoding_of(value);
        }
        server_params_[key] = value;
    }

    /**
     * @brief Handles notice response messages
     *
     * @param msg Notice response message
     */
    void
    on_notice_response(message &msg) {
        notice_message notice;
        msg.read(notice);

        if (notice_handler_) {
            deliver_notice(notice);
            return;
        }
        QB_LOG_INFO("[pgsql] Received notice" << notice);
    }

    /**
     * @brief Handles ready for query messages
     *
     * @param msg Ready for query message
     */
    void
    on_ready_for_query(message &msg) {
        // One clock read serves the query this completes and the next one process_query sends.
        _ready_clock     = qb::mono_now();
        _ready_clock_set = true;
        auto clock_guard = qb::scope_guard([this] { _ready_clock_set = false; });
        if (startup_pending_() && !_session_live) [[unlikely]] { // the startup's ReadyForQuery comes after AuthenticationOk only
            QB_LOG_CRIT("[pgsql] A ReadyForQuery before AuthenticationOk");
            fail_startup_(error::connection_error{"a ReadyForQuery before AuthenticationOk: a protocol violation"});
            return;
        }
        if (startup_pending_() && _session_live) [[unlikely]]
            _startup->settle(startup_outcome::up);
        // The ReadyForQuery of a string answered early (_ends_answered): its status is the word on that string's block. After a
        // FATAL on a ready session the peer goes on (PostgreSQL never does -- its backend has exited): that FATAL ended
        // nothing, and the link's later loss reads as the loss (QB-1283). A handshake's attempt ended at the FATAL whatever
        // follows (handshake_).
        if (_ends_answered) [[unlikely]] {
            _ends_answered.reset();
            if (_server_failed && _session_ready) {
                _server_failed = false;
                _server_error  = copy_error(no_error());
            }
        }
        if (_replan == replan_phase::owed || _replan == replan_phase::parsing) [[unlikely]] {
            if (_current_query && _session_live) {
                continue_replan_(msg);
                return;
            }
            _replan = replan_phase::none;
        }
        char stat(0);
        msg.read(stat);
        // A later COMMIT of this string ended the block, and the session is idle: the status says so before the string's
        // callback, which may end the session, as a COMMIT sent alone says it by its tag (Huly QB-1283).
        const owed_word owed = std::exchange(_owed, owed_word::none);
        if (owed > owed_word::end_error && stat == 'I') [[unlikely]]
            _txn_status = 'I';
        on_success_query();
        if (_raw_listen_seen) [[unlikely]]
            note_raw_listen_();
        if (!_session_live)
            return; // a success callback may have disconnected this session
        // I = idle, T = in transaction block, E = failed transaction (must ROLLBACK). A status that leaves a block no tag
        // counted ended it -- a later statement of a string, a COMMIT that failed (Huly QB-1283).
        if (_txn_status != 'I' && stat == 'I') [[unlikely]]
            ++_block_ends;
        if (stat == 'I' || stat == 'T' || stat == 'E')
            _txn_status = stat;
        if (owed == owed_word::end_error && stat == 'I')
            _last_txn_failed = true; // the statement that would end the block failed and ended it, rolled back
        if (_block) [[unlikely]]
            block_ready_(stat);
        if (stat == 'E') {
            QB_LOG_WARN("[pgsql] ReadyForQuery: backend session is in failed transaction "
                        "(SQLSTATE implicit); issue ROLLBACK before new commands");
        }

        if (!process_query(_current_command) && _session_live) {
            _ready_for_query = true;
            QB_LOG_DEBUG("[pgsql] Database " << conn_opts_.uri << "[" << conn_opts_.database << "]"
                                             << " is ready for query (" << stat << ")");
        }
    }

    /**
     * @brief Handles row description messages
     *
     * @param msg Row description message
     */
    void
    on_row_description(message &msg) {
        if (!_current_command)
            return;
        row_description_type fields;
        // message::read leaves its target untouched when the payload is too short, so
        // col_cnt must be initialized and the read result checked: a malformed/truncated
        // RowDescription (length the server controls) would otherwise leave col_cnt
        // indeterminate and feed garbage — possibly a negative value widening to a huge
        // size_t — into reserve()/the loop bound.
        smallint col_cnt = 0;
        if (!msg.read(col_cnt) || col_cnt < 0) {
            QB_LOG_WARN("[pgsql] RowDescription with missing or negative column count");
            if (_replan == replan_phase::parsing) [[unlikely]] {
                _replan_columns_ok = false;
                return;
            }
            _current_command->result(false);
            _current_command->on_new_row_description({});
            return;
        }
        fields.reserve(static_cast<std::size_t>(col_cnt));
        for (int i = 0; i < col_cnt; ++i) {
            field_description fd;
            if (msg.read(fd)) {
                fields.push_back(fd);
            } else {
                QB_LOG_WARN("[pgsql] Failed to read field description " << i);
                if (_replan == replan_phase::parsing) [[unlikely]] {
                    _replan_columns_ok = false;
                    return;
                }
                _current_command->result(false);
                break;
            }
        }
        if (_replan == replan_phase::parsing) [[unlikely]] {
            _replan_columns = std::move(fields); // the re-prepared statement's, not a result's (Huly QB-114)
            return;
        }
        _current_command->on_new_row_description(std::move(fields));
    }

    /**
     * @brief Handles data row messages
     *
     * @param msg Data row message
     */
    void
    on_data_row(message &msg) {
        if (!_current_command)
            return;
        row_data row;
        if (msg.read(row))
            _current_command->on_new_data_row(std::move(row));
        else {
            QB_LOG_WARN("[pgsql] Failed to read data row");
            _current_command->result(false);
        }
    }

    /**
     * @brief Handles parse complete messages
     *
     * @param msg Parse complete message
     */
    void
    on_parse_complete(message &) {
        QB_LOG_DEBUG("[pgsql] Parse complete");
    }

    /**
     * @brief Handles parameter description messages
     *
     * @param msg Parameter description message
     */
    void
    on_parameter_description(message &) {
        QB_LOG_DEBUG("[pgsql] Parameter descriptions");
    }

    /**
     * @brief Handles bind complete messages
     *
     * @param msg Bind complete message
     */
    void
    on_bind_complete(message &) {
        _query_bound = true; // its statement's plan is valid: a stale plan raised after this is the caller's (Huly QB-114)
        QB_LOG_DEBUG("[pgsql] Bind complete");
    }

    /**
     * @brief Handles no data messages
     *
     * @param msg No data message
     */
    void
    on_no_data(message &) {
        QB_LOG_DEBUG("[pgsql] No data");
    }

    /**
     * @brief Handles portal suspended messages
     *
     * @param msg Portal suspended message
     */
    void
    on_portal_suspended(message &) {
        QB_LOG_DEBUG("[pgsql] Portal suspended");
    }

    /**
     * @brief Handles empty query response messages
     *
     * Sent by the server when an empty query string is received.
     * Treated as a successful no-op — the server will follow with ReadyForQuery.
     *
     * @param msg Empty query response message
     */
    void
    on_empty_query_response(message &) {
        QB_LOG_DEBUG("[pgsql] Empty query response");
    }

    /**
     * @note COPY is a product feature: `copy_in()` streams **COPY FROM STDIN** from a source and
     *       `copy_out()` hands **COPY TO STDOUT** CopyData chunks to a sink (the handlers below and
     *       the API further down). CopyBoth -- replication's bidirectional mode -- is NOT supported:
     *       `on_copy_both_response` handles it as a COPY OUT and logs a warning.
     */

    /**
     * @brief Abort a COPY FROM STDIN (client → server) with a CopyFail.
     *
     * COPY is issued over the SIMPLE query protocol (a 'Q' message), which has NO Sync
     * framing: the server replies to a CopyFail with ErrorResponse + a single
     * ReadyForQuery. Send ONLY CopyFail — appending a Sync (extended-protocol recovery)
     * would make the backend emit a SECOND ReadyForQuery and desynchronize the command
     * queue (premature completion / double-dispatch of any queued command).
     */
    void
    send_copy_fail() {
        message fail(copy_fail_tag);
        fail.write(std::string("qbm-pgsql: COPY FROM STDIN aborted by client"));
        send_message(fail);
    }

    /**
     * @brief NotificationResponse (LISTEN/NOTIFY)
     *
     * @see https://www.postgresql.org/docs/current/protocol-message-formats.html
     */
    void
    on_notification_response(message &msg) {
        integer     pid{};
        std::string channel;
        std::string payload;
        if (!msg.read(pid) || !msg.read(channel) || !msg.read(payload)) {
            QB_LOG_WARN("[pgsql] Malformed NotificationResponse");
            return;
        }
        ++_stats.notifications_received;
        ::qb::pg::notification n;
        n.server_backend_pid = static_cast<int>(pid);
        n.channel            = std::move(channel);
        n.payload            = std::move(payload);
        if (_state != qb::io::connection_state::ready) [[unlikely]] {
            // The replayed LISTEN is live while the hook still runs: what arrives now waits for `ready`,
            // behind the gap the new session opened (Huly QB-111).
            _held_notifications.push_back(std::move(n));
            return;
        }
        deliver_notification_(std::move(n));
    }

    /// Hand one NOTIFY to the consumer, the plain database's handler, or the log.
    void
    deliver_notification_(::qb::pg::notification &&n) {
        const ended_callables::frame under{_ended};
        if constexpr (!std::is_same_v<NotifyDerived, void>) {
            static_cast<NotifyDerived *>(this)->consume_pg_notify(std::move(n));
        } else if (inbound_notify_handler_) {
            inbound_notify_handler_->value(std::move(n)); // replaced while it runs, it waits in `_ended`
        } else {
            QB_LOG_INFO("[pgsql] NOTIFY pid=" << n.server_backend_pid << " channel=" << n.channel << " payload=" << n.payload);
        }
    }

    /**
     * @brief CopyInResponse — server expects COPY data from client
     */
    void
    on_copy_in_response(message &msg) {
        const ended_callables::call under{_ended}; // the source may be detached while it runs
        char                        overall{};
        smallint                    ncols{};
        if (!msg.read(overall) || !msg.read(ncols)) {
            QB_LOG_WARN("[pgsql] Malformed CopyInResponse");
            send_copy_fail();
            return;
        }
        if (ncols < 0 || ncols > 4096) {
            QB_LOG_WARN("[pgsql] CopyInResponse invalid column count " << ncols);
            on_error_query(error::client_error{"Malformed CopyInResponse from server"});
            send_copy_fail();
            return;
        }
        for (int i = 0; i < ncols; ++i) {
            smallint fmt{};
            if (!msg.read(fmt)) {
                send_copy_fail();
                return;
            }
        }
        auto        copy   = _active_copy_operation;
        auto *const source = copy ? copy->source.get() : nullptr; // detached while it runs, it waits in `_ended`
        if (!source || !source->value) {
            QB_LOG_WARN("[pgsql] CopyInResponse with no copy_in() source registered; failing the COPY");
            on_error_query(error::client_error{"COPY FROM STDIN requires copy_in() with a data source"});
            send_copy_fail();
            return;
        }
        // Stream the client-provided data: each source() chunk becomes a CopyData
        // message (raw bytes), then CopyDone. The server replies CommandComplete +
        // ReadyForQuery, which resolves the copy_in() awaiter. A throwing source aborts
        // the COPY cleanly with CopyFail rather than corrupting the protocol stream.
        try {
            // CopyData may split at ANY byte boundary, so cap each message body well
            // under the int32 wire length field: a single >2 GiB chunk would otherwise
            // wrap message::length() and desynchronize the stream.
            static constexpr std::size_t kMaxCopyDataBody = 1u << 30; // 1 GiB
            while (true) {
                std::optional<std::string> chunk = source->value();
                if (!_session_live)
                    return; // the source may have disconnected the session
                // The source may destroy its own awaiting coroutine. Its scope guard
                // detaches the callback, which waits in `_ended` until this call is
                // over. Do not call it again or send its returned bytes.
                if (_active_copy_operation != copy || copy->source.get() != source) {
                    QB_LOG_WARN("[pgsql] copy_in source detached during callback; aborting the COPY with CopyFail");
                    send_copy_fail();
                    return;
                }
                if (!chunk)
                    break;
                std::string_view rest{*chunk};
                while (!rest.empty()) { // empty chunk -> skipped; large chunk -> split
                    const std::size_t take = std::min(rest.size(), kMaxCopyDataBody);
                    message           d(copy_data_tag);
                    d.write_sv(rest.substr(0, take));
                    send_message(d);
                    rest.remove_prefix(take);
                }
            }
        } catch (...) {
            QB_LOG_WARN("[pgsql] copy_in source threw; aborting the COPY with CopyFail");
            if (_session_live)
                send_copy_fail();
            return;
        }
        if (!_session_live)
            return;
        message done(copy_done_tag);
        send_message(done);
    }

    /**
     * @brief CopyOutResponse — server will send COPY data (COPY ... TO STDOUT)
     */
    void
    on_copy_out_response(message &msg) {
        char     overall{};
        smallint ncols{};
        if (!msg.read(overall) || !msg.read(ncols)) {
            QB_LOG_WARN("[pgsql] Malformed CopyOutResponse");
            msg.discard_remaining();
            return;
        }
        if (ncols < 0 || ncols > 4096) {
            QB_LOG_WARN("[pgsql] CopyOutResponse invalid column count " << ncols);
            msg.discard_remaining();
            return;
        }
        for (int i = 0; i < ncols; ++i) {
            smallint fmt{};
            if (!msg.read(fmt)) {
                msg.discard_remaining();
                return;
            }
        }
        QB_LOG_DEBUG("[pgsql] CopyOutResponse received (data will pass as CopyData messages)");
    }

    /**
     * @brief CopyBothResponse — bidirectional COPY (replication / rare)
     */
    void
    on_copy_both_response(message &msg) {
        on_copy_out_response(msg);
        QB_LOG_WARN("[pgsql] CopyBothResponse: bidirectional COPY not fully supported");
    }

    /**
     * @brief CopyData from server during COPY OUT / BOTH (payload is opaque row bytes)
     */
    void
    on_copy_data(message &msg) {
        // During a COPY ... TO STDOUT, hand the opaque payload (one row, or a chunk in
        // binary format) to the active sink without copying. No sink -> drop the chunk.
        // The operation owns the callable through ordinary rows. Detached while it runs,
        // the callable waits in `_ended` until this call is over; finish_copy retains the
        // operation in the outermost invocation before clearing its owners.
        const ended_callables::call under{_ended};
        auto *const                 copy = _active_copy_operation.get();
        auto *const                 sink = copy ? copy->sink.get() : nullptr;
        if (sink && sink->value) {
            const std::string_view chunk = msg.remaining();
            if (!chunk.empty()) {
                typename CopyOperation::SinkInvocation invocation(*copy);
                sink->value(chunk);
            }
        }
        msg.discard_remaining();
    }

    /**
     * @brief CopyDone from server (end of COPY OUT data stream)
     */
    void
    on_copy_done(message &msg) {
        QB_LOG_DEBUG("[pgsql] CopyDone (server)");
        msg.discard_remaining();
    }

    /**
     * @brief CloseComplete — acknowledgment of Close (frontend); usually empty body
     */
    void
    on_close_complete(message &msg) {
        QB_LOG_DEBUG("[pgsql] CloseComplete");
        msg.discard_remaining();
    }

    /**
     * @brief FunctionCallResponse — legacy fast-path function protocol (rare)
     */
    void
    on_function_call_response(message &msg) {
        QB_LOG_WARN("[pgsql] FunctionCallResponse (V): fast-path function protocol not "
                    "implemented; message ignored");
        msg.discard_remaining();
    }

    /**
     * @brief Handles unrecognized messages
     *
     * @param msg Unhandled message
     */
    void
    on_unhandled_message(message &msg) {
        // NegotiateProtocolVersion: this client asks for protocol 3.0, and PostgreSQL's startup code (ProcessStartupPacket)
        // then sends one for the `_pq_.` options it does not know alone. The session goes on without them; one that answers
        // nothing this client asked is refused, as in libpq's pqGetNegotiateProtocolVersion3 (17: every such message; 18:
        // "server negotiated but asks for no changes", "a parameter that was not requested").
        if (msg.tag() == 'v' && startup_pending_()) [[unlikely]] {
            if (const auto refused = negotiation_refusal_(msg); !refused.empty()) {
                QB_LOG_CRIT("[pgsql] " << refused);
                fail_startup_(error::connection_error{refused});
                return;
            }
            _auth->negotiated = true;
            QB_LOG_WARN("[pgsql] The server does not know a protocol option (_pq_.) of this client's start-up: the session goes on without it");
            return;
        }
        QB_LOG_WARN("[pgsql] Unhandled backend message tag " << (char) msg.tag() << " (length " << msg.length()
                                                             << ") — check protocol coverage");
    }

    /**
     * @brief Message routing table
     *
     * Maps PostgreSQL protocol message tags to their handler methods.
     */
    inline static const qb::unordered_flat_map<int, void (Database<QB_IO_, NotifyDerived>::*)(message &)> routes_ = {
        {authentication_tag, &Database::on_authentication},
        {command_complete_tag, &Database::on_command_complete},
        {backend_key_data_tag, &Database::on_backend_key_data},
        {error_response_tag, &Database::on_error_response},
        {parameter_status_tag, &Database::on_parameter_status},
        {notice_response_tag, &Database::on_notice_response},
        {notification_resp_tag, &Database::on_notification_response},
        {ready_for_query_tag, &Database::on_ready_for_query},
        {row_description_tag, &Database::on_row_description},
        {data_row_tag, &Database::on_data_row},
        {parse_complete_tag, &Database::on_parse_complete},
        {parameter_description_tag, &Database::on_parameter_description},
        {bind_complete_tag, &Database::on_bind_complete},
        {no_data_tag, &Database::on_no_data},
        {portal_suspended_tag, &Database::on_portal_suspended},
        {empty_query_response_tag, &Database::on_empty_query_response},
        {copy_in_response_tag, &Database::on_copy_in_response},
        {copy_out_response_tag, &Database::on_copy_out_response},
        {copy_both_response_tag, &Database::on_copy_both_response},
        {copy_data_tag, &Database::on_copy_data},
        {copy_done_tag, &Database::on_copy_done},
        {close_complete_tag, &Database::on_close_complete},
        {function_call_resp_tag, &Database::on_function_call_response}
    };

public:
    /**
     * @brief Default constructor
     *
     * Creates a database client without connection information.
     * The client is initialized but not connected to any database.
     * Use the connect() method with connection options to establish a connection.
     */
    Database()
        : Transaction(storage_) {
        (void) end_words::get();
    }

    /**
     * @brief Constructs a database client with connection options
     *
     * Initializes the client with the given connection options but does not
     * establish a connection immediately. Call connect() to initiate the connection.
     *
     * @param opts Connection string in the format
     * "tcp://user:password@host:port[database]". A malformed string throws std::runtime_error.
     */
    explicit Database(std::string const &opts)
        : Transaction(storage_)
        , conn_opts_(connection_options::parse(opts)) {
        (void) end_words::get();
    }

    /**
     * @brief Destructor
     *
     * Marks the connection gone for every engine coroutine that is still suspended (they check the
     * liveness token before touching `*this`), and settles the protocol-handshake wait, which no message
     * can settle any more, so its attempt unwinds instead of staying suspended; a run that waits between
     * two attempts, and an attempt whose transport is being made, are let go the same way and answer `false`
     * at the next loop pass. A session copied out of a handshake hook fails from here on with "handshake over". The
     * socket is closed by the TCP client base class.
     *
     * @note A database destroyed directly by one of its own callbacks is undefined behaviour, as in 3.3.0: let the callback
     *       own the last reference, or call `disconnect()` and destroy the database once the callback has returned. Three hooks
     *       may, where readme/connection.md says so. A Debug build stops there and says so (Huly QB-1363).
     */
    ~Database() {
        // The call that runs the callback goes on with the connection. A hook the connection's own run tells is one call, and
        // nothing is read after it: on_connected(), on_retry(), and on_down() of a connect() that failed. std::exit() from a
        // callback is legal: it ends the thread's loop before the databases in static storage.
        assert(((_ended.calls() <= _hooks_told && _drain_depth == 0)
                || qb::io::async::detail::thread_loop().phase != qb::io::async::detail::thread_loop_phase::alive)
               && "a database was destroyed by its own callback: let the callback own the last reference, or call disconnect() and "
                  "destroy the database once the callback has returned");
        // An await() pumping on it -- a hook destroyed it -- returns at once, reading nothing of it again (QB-1283).
        for (auto *frame = std::exchange(_await_frames, nullptr); frame != nullptr; frame = frame->prev)
            frame->gone = await_frame::gone_t::connection_destroyed;
        discard_(); // what is queued goes with it: none of its callbacks runs, a fluent node's included
        end_session_by_destruction_();
        _streams->forget(); // a stream frame that outlives it gives back nothing, and no waiter resumes into it
        _alive.finish();
        _gate->live      = 0;
        _gate->admitting = false;
        if (auto startup = std::exchange(_startup, nullptr))
            startup->settle(startup_outcome::failed);
        if (auto replay = std::exchange(_replay, nullptr))
            replay->settle(std::move(replay->destroyed));
        release_waits_();
        release_hook_();
    }

    /**
     * @struct connect_awaiter
     * @brief Coroutine awaiter for `co_await db.connect()` (see also `run_sync` in tests): `true` once the
     *        connection is ready.
     * @details Ready means the whole handshake ran on the new connection: authentication, the first
     *          ReadyForQuery, the hook installed with `set_handshake()` and the replay of the listened
     *          channels (Huly QB-111). Resolves `false` when the attempt failed, was refused or was
     *          superseded by `disconnect()` -- the connection is then `down`, `down_reason()` says why and
     *          `error()` holds the failure -- and at once when a connection, a handshake or a reconnection
     *          run is already in progress. Resolves `true` at once on a connection that is already ready.
     *
     *          Each await answers of the connection as it is then (Huly QB-1342), and nothing of the connection changes
     *          before an attempt begins. A form given options -- a string, a struct -- keeps them for all its awaits: on
     *          a ready connection it answers `true` only when the session was made under equal options, else `false`,
     *          logged naming the field that differs, the session left as it is; on a connection idle or down it connects
     *          under them, and they become the connection's when that attempt BEGINS (Huly QB-1284; through 3.3.0 the
     *          options were written at the call). So two calls made one after the other and awaited later each ask for
     *          their own, and a call that is never awaited leaves the connection's options as they were. Made while a
     *          connection, a handshake or a run is in progress it is refused there and then: it answers `false`
     *          whenever it is awaited, until an await finds the connection ready.
     *          A form given a transport too adopts it when awaited (Huly QB-1096), and a transport serves once: made on a
     *          connection that is ready or busy, or awaited on one, it closes it and answers `false`, as it does awaited
     *          again; destroyed unawaited, it closes it.
     *
     *          From a completion callback of this connection -- the success or error callback of a query it ran or
     *          had queued, a fluent `.then()` / `.error()`, the failure callback of a query a `disconnect()` or a lost
     *          link drained; not the error callback of a query refused at once on a connection that is not ready,
     *          under which nothing of the connection runs --, a
     *          connect() may be BEGUN (spawned, after a `disconnect()` or on a connection the callback finds `down`):
     *          no link is installed and no session started while such a callback runs, whoever called it, nor while
     *          the last link's teardown is owed or running; the attempt waits, and goes on once the callback has
     *          returned. It must not be AWAITED there to its end (`run_sync(db.connect())`, a loop run until it
     *          answers): the wait is bounded by the attempt's own deadline (`connect_timeout`), at which the attempt
     *          fails -- `false`, `error()` reading `connection timeout: a completion callback of this connection had
     *          not returned at the attempt's deadline` (or `the last link's teardown was not over ...`), no
     *          StartupMessage sent -- so such a callback gets `false` after that deadline, never a link. The
     *          attempts of a reconnection run wait the same way (Huly QB-1278, QB-1283).
     *          That deadline is the attempt's, and it is ONE deadline: `connect_timeout` after the attempt began --
     *          the `co_await` of a connect() or of an adoption, the start of each attempt of a run -- for its three
     *          steps together, the transport, this wait and the handshake. No step starts the clock again: the wait
     *          has what the transport left, the handshake what the wait left, and a callback that waits gets `false`
     *          one deadline after its call (Huly QB-1284; through 3.3.0 the transport and the handshake each had the
     *          whole of it). A wait the deadline ends is over whatever holds the link then: an attempt let
     *          go as its deadline falls installs nothing, `error()` reading `connection timeout: the attempt's
     *          deadline fell while it waited ...`. An expired wait ends as an attempt that failed: `down` with
     *          `down_reason::peer` for a plain `connect()` or an adoption (the peer was reached; what held the link
     *          was the client's own callback), one more attempt for a run -- `on_retry`, the back-off, and at the
     *          end `reconnection attempts exhausted -- the last attempt: connection timeout: ...`. An attempt that
     *          waits holds a transport already made (TCP, and TLS for a secure database) idle for up to that
     *          deadline; a server may close it meanwhile (PostgreSQL's `authentication_timeout`), and the attempt
     *          then fails as a lost link. A completion callback must not destroy its Database either: the frames
     *          under it still write to it when it returns.
     */
    struct connect_awaiter {
        Database<QB_IO_, NotifyDerived>                  &db;
        qb::duration                                      timeout{};
        std::shared_ptr<connect_completion>               done{};    ///< of the last await, when it asked for an attempt
        std::optional<typename QB_IO_::transport_io_type> adopted{}; ///< the transport to run the handshake on, if any
        std::optional<given_options>                      given{};   ///< the options of its attempts, the connection's once one begins
        bool                                refused{false};          ///< at each await: the string it was given, or its transport's one use
        bool                                made_busy{false};        ///< refused by its call, until an await finds the connection ready
        bool                                ready{false};            ///< what the last await answers when it asked for no attempt
        qb::io::async::detail::foreign_wait wake{};                  ///< of a coroutine type of the program: its wake's place, and its wake

        explicit connect_awaiter(Database<QB_IO_, NotifyDerived> &d, qb::duration t = qb::duration::zero()) noexcept
            : db(d)
            , timeout(t) {}

        connect_awaiter(Database<QB_IO_, NotifyDerived> &d, typename QB_IO_::transport_io_type &&raw_io)
            : db(d)
            , adopted(std::in_place, std::move(raw_io)) {}

        ~connect_awaiter() {
            if (done)
                done->waiter = {}; // a frame destroyed while connecting is never resumed
        }

        connect_awaiter(connect_awaiter const &)            = delete;
        connect_awaiter &operator=(connect_awaiter const &) = delete;
        connect_awaiter(connect_awaiter &&)                 = default;
        connect_awaiter &operator=(connect_awaiter &&)      = default;

        /// Never: await_suspend() decides, and resumes at once when there is nothing to wait for.
        [[nodiscard]] bool
        await_ready() const noexcept {
            return false;
        }

        template <typename Promise>
        bool
        await_suspend(std::coroutine_handle<Promise> h) {
            qb::io::async::track_suspension(h, "pgsql connect");
            done.reset(); // what an earlier await was answered is no word on this one
            ready = false;
            if (refused)
                return false;
            if (!adopted && db._state == qb::io::connection_state::ready) {
                made_busy = false;
                ready     = !given || db.made_under_(given->options);
                return false;
            }
            if (made_busy)
                return false;
            wake.prepare(h);
            auto completion = std::make_shared<connect_completion>();
            if (!begin(completion))
                return false; // busy, or ready for an adoption: resolves false at once
            done         = std::move(completion);
            done->waiter = h; // now that it began, and from the loop: a throw above leaves no handle behind
            return true;
        }

        [[nodiscard]] bool
        await_resume() noexcept {
            wake.resumed();
            return done ? done->ok : ready;
        }

    private:
        /// Ask for the attempt of this await; false when the connection is busy, nothing of it changed.
        bool
        begin(std::shared_ptr<connect_completion> const &completion) {
            auto        options = given; // each await connects under those it was given: the attempt takes a copy
            auto *const carried = options ? &*options : nullptr;
            if (!adopted)
                return db.begin_connect_(carried, timeout, completion);
            refused        = true;                                 // a transport serves once
            auto transport = std::exchange(adopted, std::nullopt); // not adopted, it closes here
            return db.begin_adopt_(std::move(*transport), carried, timeout, completion);
        }
    };

    /**
     * @brief Start async connection (`co_await` or `run_sync(db.connect())`): `true` once the connection
     *        is ready (see `connect_awaiter`). One attempt; `connect_with_retry()` makes several.
     */
    [[nodiscard]] connect_awaiter
    connect() {
        return connect_awaiter{*this, qb::duration::zero()};
    }

    /** @brief Same as connect() with an explicit timeout override: the one deadline of the whole attempt, counted
     *         from the `co_await` -- the transport, the wait for the previous link's end and the handshake up to
     *         ready share it (Huly QB-1284). Zero or less: the connection's own `connect_timeout`, else 10 s. */
    [[nodiscard]] connect_awaiter
    connect(qb::duration timeout) {
        return connect_awaiter{*this, timeout};
    }

    /** @brief Parse connection string then connect: the string defines this connection's options -- whatever an
     *         earlier form set and the string does not carry is the default (a conninfo string's model), but the
     *         keepalive `enable_keepalive()` asked for, which holds. The options
     *         change only while the connection is idle or down: a connection in progress, and the reconnection run
     *         that may follow a session, keep theirs. On a ready connection: `true` only when the session was made under
     *         equal options, else `false` at once, logged naming the field that differs (3.3.0 answered `true`). A string
     *         it refuses, which the call reads: `false` at each await, never a throw -- on a connection that is ready or in
     *         progress the session, the attempt and error() left as they are, the refusal logged; idle or down, error()
     *         names it; connection_options::parse() on it says why (Huly QB-1283). The call keeps its options, which are
     *         installed when an attempt begins, at the `co_await`; `connect_awaiter` says what each await answers. */
    [[nodiscard]] connect_awaiter
    connect(std::string const &conn_opts) {
        auto opts = parse_or_refuse_(conn_opts);
        if (!opts)
            return refused_awaiter_();
        return connect(std::move(*opts));
    }

    /// A connection string a connect form is given: its options, or nothing -- the form then answers false at once. On a
    /// connection that is ready or in progress the refusal is logged and error() is left as it is -- it is that session's
    /// word, or that attempt's: a call that is refused there changes nothing (Huly QB-1284) --; idle or down, error()
    /// names the refusal. connection_options::parse() on the same string throws naming it (Huly QB-1283).
    [[nodiscard]] std::optional<connection_options>
    parse_or_refuse_(std::string const &conn_opts) {
        try {
            return connection_options::parse(conn_opts);
        } catch (std::bad_alloc const &) {
            throw; // no verdict on the string: the caller's to know (Huly QB-1284)
        } catch (std::exception const &e) {
            if (_state == qb::io::connection_state::ready)
                QB_LOG_WARN("[pgsql] connect() on a ready connection: " << e.what() << ": refused, the session left as it is");
            else if (_state != qb::io::connection_state::idle && _state != qb::io::connection_state::down)
                QB_LOG_WARN("[pgsql] connect() while a connection is in progress: " << e.what() << ": refused, the attempt left as it is");
            else
                own_error_(error::client_error{e.what()});
            return std::nullopt;
        }
    }

    /// An awaiter that answers false at each await: what its call decided.
    [[nodiscard]] connect_awaiter
    refused_awaiter_() noexcept {
        connect_awaiter awaiter{*this};
        awaiter.refused = true;
        return awaiter;
    }

    /// The first field in which `opts` differs from the options the last connect was given -- every field but the alias, a
    /// label --, or null. A keepalive equal to the one enable_keepalive() set since is no difference: the links have it.
    [[nodiscard]] char const *
    options_differ_(connection_options const &opts) const noexcept {
        auto const &now = conn_opts_;
        // Whose keepalive to compare with: when `opts` carries what enable_keepalive() set, its own.
        auto const &set = _keepalive == keepalive_settings{opts.keepalive_interval, opts.keepalive_idle, opts.keepalive_probes} ? opts : now;
        return !same_scheme_(opts.schema, now.schema)                     ? "schema"
               : opts.uri != now.uri                                      ? "uri"
               : opts.database != now.database                            ? "database"
               : opts.user != now.user                                    ? "user"
               : opts.password != now.password                            ? "password"
               : opts.connect_timeout != now.connect_timeout              ? "connect_timeout"
               : opts.ssl_verify != now.ssl_verify                        ? "ssl_verify"
               : opts.ssl_root_cert != now.ssl_root_cert                  ? "ssl_root_cert"
               : opts.ssl_cert != now.ssl_cert                            ? "ssl_cert"
               : opts.ssl_key != now.ssl_key                              ? "ssl_key"
               : opts.keepalive_interval != set.keepalive_interval        ? "keepalive_interval"
               : opts.keepalive_probes != set.keepalive_probes            ? "keepalive_probes"
               : opts.keepalive_idle != set.keepalive_idle                ? "keepalive_idle"
               : opts.channel_binding != now.channel_binding              ? "channel_binding"
               : !same_require_auth_(opts.require_auth, now.require_auth) ? "require_auth"
                                                                          : nullptr;
    }

    /// The two spellings of a Unix socket's scheme are one.
    [[nodiscard]] static bool
    same_scheme_(std::string const &a, std::string const &b) noexcept {
        return a == b || (detail::unix_socket(a) && detail::unix_socket(b));
    }

    /// Two require_auth lists that parse to the same methods -- order and blanks make no difference -- are equal.
    [[nodiscard]] static bool
    same_require_auth_(std::string const &a, std::string const &b) noexcept {
        if (a == b)
            return true;
        try {
            std::string refused_a, refused_b;
            const auto  methods_a = qb::pg::detail::require_auth_methods(a, refused_a);
            const auto  methods_b = qb::pg::detail::require_auth_methods(b, refused_b);
            return refused_a.empty() && refused_b.empty() && methods_a == methods_b;
        } catch (...) {
            return false;
        }
    }

    /// Whether the session of a READY connection was made under `opts`; false is logged, naming what differs.
    [[nodiscard]] bool
    made_under_(connection_options const &opts) const noexcept {
        [[maybe_unused]] char const *const field = options_differ_(opts);
        if (!field)
            return true;
        QB_LOG_WARN("[pgsql] connect() on a ready connection made under other options (" << field
                                                                                         << " differs): refused, the session left as it is");
        return false;
    }

    /**
     * @brief Connect with a fully-specified options struct.
     *
     * The connection string carries `user`/`password`/`host:port`/`database` and the parameters
     * `channel_binding`, `require_auth`, `ssl_verify`; use this overload to also set the fields it does
     * not carry -- `connect_timeout`, the TLS material, the keepalive settings. Typical: `auto o =
     * connection_options::parse(dsn); o.ssl_verify = ssl_verify_mode::full; co_await db.connect(o);`. The
     * struct defines this connection's options, as a string does; they change only while the connection is
     * idle or down. On a ready connection: `true` only when the session was made under equal options -- those
     * its connect was given, whatever `enable_keepalive()` set since, or those with what it set --, else
     * `false` at once, logged naming the field that differs -- never a silent `true` (3.3.0 answered `true`
     * and kept the session's, `ssl_verify` included). The call keeps `opts`, which are installed when an attempt
     * begins, at the `co_await`: until then the connection's options are those it had (Huly QB-1284). Made while a
     * connection is in progress, whose options `opts` cannot be, it is refused there (see `connect_awaiter`).
     */
    [[nodiscard]] connect_awaiter
    connect(connection_options opts) {
        connect_awaiter awaiter{*this};
        awaiter.given = given_options{std::move(opts), _keepalive_asks};
        awaiter.made_busy =
            _state != qb::io::connection_state::ready && _state != qb::io::connection_state::idle && _state != qb::io::connection_state::down;
        return awaiter;
    }

    /**
     * @brief Connect with exponential-backoff retry: the policy's attempts, each a transport connect and a
     *        whole handshake, until the connection is ready (Huly QB-111).
     *
     * Attempt 1 is immediate; between attempts the run sleeps the policy's `next_delay()` (jittered) and
     * calls `on_retry(attempt, next_delay)` first. The run ends at once, `down` with `handshake_refused`, on a
     * verdict of authentication, from any of its three parties: the server's on this connection -- its credentials or
     * its database refused (SQLSTATE class 28, 3D000) --; this connection's on the server -- its link did not finish the
     * exchange the options require (a signature that does not verify, a final message before this link's proof, an
     * exchange skipped) or, by what it offers, cannot (`channel_binding`, `require_auth`) --; the application's -- its
     * handshake hook refused the session. Everything below or beside authentication fails the attempt, and the policy
     * decides: the link (refused, lost), its TLS (a certificate the client refuses), a server that is busy (53300,
     * 57P03: any other class of FATAL), a message the protocol does not allow at that point (Huly QB-1286). A spent
     * policy ends it `down` with `retries_exhausted`, `error()` reading `reconnection attempts exhausted --
     * the last attempt: ` and that attempt's error -- the words alone for a policy of zero attempts, which
     * makes none (Huly QB-1283). Resolves `false` at once when a connection, a
     * handshake or a run is already in progress. A `disconnect()` made while the run waits between two
     * attempts ends that wait, and so does the connection's destruction: the task answers `false` at the
     * caller's next loop pass, not when the back-off is over, and touches nothing of a connection that is gone.
     * An attempt whose transport is still being made is let go the same way. A run whose awaiting coroutine
     * is DESTROYED leaves the connection as it was -- `connecting`, or `handshaking` when its handshake was running:
     * its hook goes with it -- at once from outside any coroutine, from the loop when it is reclaimed from a drain
     * (`with_deadline()`, `when_any()`) --, its link stays installed until the attempt's deadline drops it -- and every
     * `connect()` answers `false` at once, until a `disconnect()`, which whoever destroyed it must call.
     *
     * @param policy The attempts and their backoff (defaults: unlimited attempts).
     * @return A task yielding `true` once the connection is ready, `false` otherwise.
     */
    qb::io::async::task<bool>
    connect_with_retry(RetryPolicy policy = RetryPolicy{}) {
        if (_state == qb::io::connection_state::ready)
            co_return true;
        if (!begin_lifecycle_([](std::uint64_t) {}))
            co_return false;
        const auto alive = _alive;
        const auto epoch = _epoch;
        bool       ok    = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::run, alive, epoch, qb::mono_now());
        } catch (...) {
            end_run_(run_mode::run, alive, epoch);
        }
        co_return ok;
    }

    /** @brief Parse connection string then `connect_with_retry(policy)`: the string defines the run's options (they
     *         change only while idle or down; on a ready connection, `true` only under equal options). A string it
     *         refuses: `false`, as connect(dsn) answers it (Huly QB-1283). The task owns a copy of the string from the
     *         call on: made from a temporary and awaited in a later statement, it reads its own -- the string is still
     *         read when the task first runs, and judged there as connect(dsn) judges it. The copy is made by the call,
     *         which is refused its memory there (`std::bad_alloc`), the connection untouched (Huly QB-1284). */
    qb::io::async::task<bool>
    connect_with_retry(std::string const &conn_opts, RetryPolicy policy = RetryPolicy{}) {
        // Not a coroutine: one that takes `conn_opts` by reference keeps the reference, and reads at its first
        // resumption a string that may have ended with the statement that made the task.
        return run_under_string_(std::string{conn_opts}, std::move(policy));
    }

private:
    /// connect_with_retry(dsn, policy) on a string of its own: read when the task first runs.
    qb::io::async::task<bool>
    run_under_string_(std::string conn_opts, RetryPolicy policy) {
        auto opts = parse_or_refuse_(conn_opts);
        if (!opts)
            co_return false;
        co_return co_await connect_with_retry(std::move(*opts), std::move(policy));
    }

public:
    /** @brief `connect_with_retry(policy)` under `opts`: the struct defines the run's options, as a string does --
     *         a run can be required to bind, or restricted to a method, without a DSN. They change
     *         only while idle or down; on a ready connection, `true` only when the session was made under equal options,
     *         else `false`, logged naming the field that differs. The task owns `opts` and installs them when its run
     *         begins -- at its first resumption, on a connection it finds idle or down --, never before, and never for a
     *         run that does not begin (Huly QB-1284). */
    qb::io::async::task<bool>
    connect_with_retry(connection_options opts, RetryPolicy policy = RetryPolicy{}) {
        if (_state == qb::io::connection_state::ready) {
            if ([[maybe_unused]] char const *const field = options_differ_(opts)) {
                QB_LOG_WARN("[pgsql] connect_with_retry() on a ready connection made under other options ("
                            << field << " differs): refused, the session left as it is");
                co_return false;
            }
            co_return true;
        }
        {
            given_options given{std::move(opts), _keepalive_asks};
            if (!begin_lifecycle_([](std::uint64_t) {}, &given))
                co_return false; // a connection, a handshake or a run in progress: it keeps its options
        }
        // From here as connect_with_retry(policy), in this frame: once the lifecycle has begun, nothing asks for the frame
        // of another coroutine outside the guarded call -- refused its memory, the run would never start, and the
        // connection would stay `connecting`.
        const auto alive = _alive;
        const auto epoch = _epoch;
        bool       ok    = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::run, alive, epoch, qb::mono_now());
        } catch (...) {
            end_run_(run_mode::run, alive, epoch);
        }
        co_return ok;
    }

    /**
     * @brief Arm the reconnection run for a lost ready connection (Huly QB-111).
     * @details A loss the client did not ask for -- the server closed or reset the link, a message the
     *          parser refused -- starts a run of the policy's attempts, each one a whole handshake
     *          (authentication, the hook, the replay of the listened channels); an explicit
     *          `disconnect()` never does. The policy is read when the loss happens: arming it later arms
     *          the next loss. Work submitted while the connection is not ready is refused, as before
     *          (`connection is not established`); what was in flight when the link dropped fails once, with
     *          `database disconnected`, and is never replayed.
     * @param policy Retry/backoff policy of the run.
     * @return *this
     */
    Database<QB_IO_, NotifyDerived> &
    enable_auto_reconnect(RetryPolicy policy = RetryPolicy{}) noexcept {
        set_policy_(std::move(policy));
        return *this;
    }

    /** @brief Disarm the reconnection run for the next loss (a run in progress still finishes). */
    Database<QB_IO_, NotifyDerived> &
    disable_auto_reconnect() noexcept {
        set_policy_(std::nullopt);
        return *this;
    }

    /** @brief Whether a reconnection run is in progress: from the loss until it is ready or down. */
    [[nodiscard]] bool
    is_reconnecting() const noexcept {
        return _recovering;
    }

    /**
     * @brief Whether the connection is ready: the whole handshake ran on the current link (Huly QB-111).
     * @details `state() == qb::io::connection_state::ready`. Until 3.3 this was the io base's flag, true
     *          on a database that had never connected; it hides that flag now.
     */
    [[nodiscard]] bool
    is_connected() const noexcept {
        return _state == qb::io::connection_state::ready;
    }

    /** @brief Where the connection stands (`qb::io::connection_state`, Huly QB-111). */
    [[nodiscard]] qb::io::connection_state
    state() const noexcept {
        return _state;
    }

    /** @brief Why the connection is down; meaningful in `connection_state::down` (Huly QB-111). */
    [[nodiscard]] qb::io::down_reason
    down_reason() const noexcept {
        return _down_reason;
    }

    /**
     * @brief Install the handshake hook: it runs on every connection, the first one included, after the
     *        protocol's handshake and before the connection is ready (Huly QB-111).
     * @details The hook receives a `qb::pg::handshake_session&` -- the only way to send a query while the
     *          connection is not ready -- and returns `true` to let the connection become ready. `false`, or
     *          a throw, refuses it: the connection goes `down` with `handshake_refused` and no run retries
     *          it. A query of the hook that fails is the hook's to judge; a link lost under the hook is one
     *          more attempt. Its typical work is what a new session needs before the program's own
     *          queries: `SET` a session parameter, prepare the statements the program executes by name.
     *          Set it before `connect()`; an empty function removes it. The hook is ended by what ends its
     *          attempt: at the loss of its link, at the attempt's deadline, at a `disconnect()` and at the
     *          connection's destruction a hook that has not returned is cancelled -- its coroutine destroyed where
     *          it waits. One that awaits a query of its own session is resumed by that query's failure first, and
     *          goes on to where it next waits, or to its end -- held twice: it is let go after the work in flight
     *          failed, and its end is deferred behind what was queued. The destruction is made from the loop, once
     *          no coroutine of this thread's scheduler is executing -- a millisecond after its handshake went on,
     *          at the earliest: a hook that something else had made ready by then runs until it next waits; one
     *          resumed by ANOTHER scheduler's drain that runs the loop is not seen executing, and is destroyed under
     *          its own body. So a hook let go may still be alive while the next attempt's hook runs: its session
     *          refuses. A hook that had not begun is never started; the hook of a run whose awaiting coroutine is
     *          destroyed goes with it -- at once from outside any coroutine, from the loop when reclaimed from a
     *          drain. The hook must not destroy the connection (`on_connected()` says which hooks may). What it
     *          had begun elsewhere is its own to undo, by the destructors of what its frame holds (Huly QB-1283).
     * @return *this
     */
    Database<QB_IO_, NotifyDerived> &
    set_handshake(handshake_hook hook) {
        set_hook_(_hs_hook, std::move(hook));
        return *this;
    }

    /**
     * @brief Called each time the connection becomes ready: the first connection, and after every
     *        reconnection (Huly QB-111).
     * @details Three hooks may DESTROY the connection: this one, the policy's `on_retry`, and `on_down` when it ends a
     *          `connect()`, a `connect_with_retry()` or a reconnection run that did not reach `ready` -- nothing of the
     *          connection is read after them (Huly QB-1283) --, and only with no callback of this connection on the
     *          stack under them: a drained or completion callback that runs the loop resumes the coroutine that tells
     *          them, and the connection would be freed under it. An `await()` made outside every callback and pumping
     *          on the connection returns at once, false, reading nothing of it again (QB-1283). The hook's own closure
     *          goes with the connection: touch nothing it captured afterwards. Every other callback and hook must
     *          not, as a completion callback must not: `on_disconnected`, `on_down` told at a link's loss or by a
     *          `disconnect()`, `on_notice`, `on_query_complete`, the handshake hook, a notify consumer's
     *          `on_notify`, `on_gap`, `on_notify_dropped` and `on_pg_notify_*` -- qb-io's dispatch, or the
     *          connection itself, reads the object after them (as in 3.3.0). Each may OWN the connection: what it
     *          captured ends once those calls have returned (Huly QB-1351). Defer the destruction past the callback --
     *          `qb::io::async::defer([&db] { db.reset(); })` -- and let nothing run the loop until every callback and
     *          hook of this connection on the stack has returned -- the drain, the teardown and its hooks included: the
     *          deferred destruction runs at the tail of the next loop pass anyone runs (`async::callback(fn)` without a
     *          delay would run it inline).
     */
    Database<QB_IO_, NotifyDerived> &
    on_connected(std::function<void()> hook) {
        set_hook_(_on_connected, std::move(hook));
        return *this;
    }

    /**
     * @brief Called once for every ready connection lost, with its cause (`user`, `peer`, `protocol`)
     *        (Huly QB-111).
     * @details After the work in flight on it failed, before the reconnection decision: `state()` reads
     *          `reconnecting` or `down` as the policy stands, and a hook that disarms the policy prevents
     *          the run. `on_connected` and `on_disconnected` strictly alternate. It must not destroy the
     *          connection: it runs inside the link's teardown, which reads the object after it (see
     *          `on_connected()`).
     */
    Database<QB_IO_, NotifyDerived> &
    on_disconnected(std::function<void(qb::io::down_reason)> hook) {
        set_hook_(_on_disconnected, std::move(hook));
        return *this;
    }

    /**
     * @brief Called each time the connection settles `down`, with the reason (Huly QB-111).
     * @details A loss whose error callback, or `on_disconnected` hook, began another connection does not settle
     *          `down` -- that call owns the state -- and reports none, although `state()` read `down` inside it.
     *          It may destroy the connection when it ends a `connect()`, a `connect_with_retry()` or a reconnection
     *          run that did not reach `ready`; told at a link's loss or by a `disconnect()`, it runs inside the
     *          teardown or the call that ended the link, and must not (see `on_connected()`).
     */
    Database<QB_IO_, NotifyDerived> &
    on_down(std::function<void(qb::io::down_reason)> hook) {
        set_hook_(_on_down, std::move(hook));
        return *this;
    }

    /**
     * @brief The channels this connection keeps listening on across reconnections (Huly QB-111).
     * @details Maintained by `listen()`, `unlisten()` and `unlisten_all()` when the server confirms them,
     *          replayed at the start of every new session of the same lifecycle, and cleared by an explicit
     *          `disconnect()`, which ends the session. A `LISTEN` written as SQL is not in it.
     */
    [[nodiscard]] std::set<std::string, std::less<>> const &
    listened_channels() const noexcept {
        return _listened;
    }

    /**
     * @brief Adopt an already-connected transport and run the handshake on it (Huly QB-1096).
     *
     * For a transport a program already holds -- one from a pool, one a supervisor handed over: the
     * first connection of the new lifecycle uses it, with the whole handshake (authentication, the hook
     * installed with `set_handshake()`, the LISTEN replay) under the `connect_timeout` of its options. Awaited
     * from a callback of a link whose teardown is owed or running, or from any completion callback of this
     * connection, the adoption first waits for that teardown and for the callback's return, under that same
     * deadline, counted once from the `co_await`: when it falls the adoption fails and the transport is closed,
     * no StartupMessage sent; the handshake has what the wait left (see `connect_awaiter`).
     * `conn_opts` is the session's DSN all the same: it names the user and the database the
     * StartupMessage carries, and the address a reconnection run (`enable_auto_reconnect`) or a later
     * `connect()` dials -- only the first connection adopts.
     *
     * The transport must be connected. For `tcp::ssl::database` the caller must ALSO have run the
     * PostgreSQL TLS negotiation on it -- the SSLRequest packet, the server's `'S'`, then the TLS
     * handshake -- because the client writes the StartupMessage at once, as on a plain socket.
     *
     * Resolves `true` once the connection is ready. A transport that is not open fails the attempt:
     * `false`, the connection `down` with `down_reason::peer`. While a connection, a handshake or a run is
     * in progress, or once the connection is ready, the call resolves `false` and closes the moved-in
     * transport unused -- the connection already has its link and the transport was not adopted; a plain
     * `connect()` on a ready connection resolves `true`, since it asks for no particular transport. The
     * options change only while the connection is idle or down. Until 3.3 this overload stored the
     * transport and then dialled `conn_opts` itself, so the given transport was never used. A string it
     * refuses: `false` at once and the transport closed, as connect(dsn) answers it (Huly QB-1283).
     *
     * On a connection that is ready, or while a connection, a handshake or a run is in progress, the call is refused
     * when it is MADE (Huly QB-1284): the transport is closed there, nothing of the connection changes -- neither its
     * options nor error() --, and the awaiter answers `false` whenever it is awaited, a `disconnect()` made in between
     * included. On a connection that is idle or down the options travel with the transport: both are the awaiter's
     * until it is awaited, and the options become the connection's when the adoption begins -- a transport is never
     * adopted under the options of another call. Awaited once another call has begun or made a session, it answers
     * `false`, the transport closed. A transport serves once: awaited again, `false`.
     *
     * @param conn_opts The session's DSN
     * @param raw_io The connected transport to adopt
     */
    [[nodiscard]] connect_awaiter
    connect(std::string const &conn_opts, typename QB_IO_::transport_io_type &&raw_io) {
        auto opts = parse_or_refuse_(conn_opts);
        if (!opts) {
            [[maybe_unused]] auto dropped = std::move(raw_io); // the transport it was given closes here, not adopted
            return refused_awaiter_();
        }
        return connect(std::move(*opts), std::move(raw_io));
    }

    /**
     * @brief The adoption under `opts`: the struct defines this connection's options, as the DSN does for
     *        `connect(dsn, raw_io)` -- an adopted transport can be required to bind, or restricted to a method.
     *        Everything else is `connect(dsn, raw_io)`'s: judged at the call, the options installed with the
     *        transport when the adoption begins.
     */
    [[nodiscard]] connect_awaiter
    connect(connection_options opts, typename QB_IO_::transport_io_type &&raw_io) {
        if (_state != qb::io::connection_state::idle && _state != qb::io::connection_state::down) {
            // Ready, or a connection, a handshake or a run in progress: decided now, whatever the connection is when the
            // awaiter is awaited. The transport is not adopted and closes here; the options are dropped.
            [[maybe_unused]] auto dropped = std::move(raw_io);
            return refused_awaiter_();
        }
        connect_awaiter awaiter{*this, std::move(raw_io)};
        awaiter.given = given_options{std::move(opts), _keepalive_asks}; // they travel with the transport
        return awaiter;
    }

    /**
     * @brief Set a client-supplied startup option sent in the StartupMessage (and re-sent on
     *        reconnect), e.g. `application_name`, `search_path`, `client_encoding`, `datestyle`.
     *
     * Must be called BEFORE `connect()` — the option set is serialized at handshake time. A GUC
     * settable as a startup parameter is valid (server-reported read-only parameters such as
     * `server_version` are NOT echoed back; see @ref on_parameter_status), and so is a protocol option, whose name begins
     * with `_pq_.`: a server that does not know it says so, and the session goes on without it. Returns `*this` for
     * chaining. The value is sent verbatim; the caller is responsible for a valid GUC value. A name or a value that holds a
     * null byte, which would end it there, refuses the connection (Huly QB-1284).
     */
    Database &
    set_startup_option(std::string key, std::string value) {
        client_opts_[std::move(key)] = std::move(value);
        return *this;
    }

    /** @brief Convenience for `set_startup_option("application_name", name)` (shown in
     *  `pg_stat_activity.application_name`). Call before `connect()`. */
    Database &
    application_name(std::string name) {
        return set_startup_option(std::string(options::APPLICATION_NAME), std::move(name));
    }

    /** @brief The client-supplied startup options registered so far (read-only). */
    [[nodiscard]] const client_options_type &
    startup_options() const noexcept {
        return client_opts_;
    }

    /**
     * @brief Register a handler for asynchronous NOTIFY (plain `database` only).
     *
     * Ignored for `notify_*_consumer` types (they use `on_notify` / `receive()`). Replaces any
     * previous handler. Without a handler, NOTIFY is only logged.
     */
    Database<QB_IO_, NotifyDerived> &
    on_incoming_notify(std::function<void(::qb::pg::notification &&)> fn) {
        if constexpr (std::is_same_v<NotifyDerived, void>)
            set_hook_(inbound_notify_handler_, std::move(fn));
        return *this;
    }

    /**
     * @brief Be told of every NoticeResponse the server sends on this connection (Huly QB-108).
     *
     * A notice is the non-error message a statement can emit -- `RAISE NOTICE` / `WARNING`, an
     * implicit index creation, a `DROP ... IF EXISTS` of nothing. @p fn receives every field the
     * server sent (`qb::pg::notice`, the same struct a server error keeps), on the connection's
     * thread, as the message is read; it must not drive this connection, and an exception escaping
     * it is contained and logged. Without a handler -- the default, or an empty function -- a
     * notice is logged at INFO as before. Replaces any previous handler.
     *
     * @param fn The handler, or an empty one to remove it
     * @return *this
     */
    Database<QB_IO_, NotifyDerived> &
    on_notice(std::function<void(::qb::pg::notice const &)> fn) {
        set_hook_(notice_handler_, std::move(fn));
        return *this;
    }

    /**
     * @brief Bound the connection's prepared-statement cache (default 100 statements).
     *
     * The cache is an LRU of the statements `prepare()` created on this connection (the inline
     * `query(sql, args...)` path keeps its unnamed statement in one slot of it). A named statement
     * it evicts is closed on the server as well: `Close('S', name)` travels in the message of the
     * Parse that evicted it, or — after a shrink, which evicts at once — of the next Parse or Bind,
     * so the backend holds no more named statements than the cache does. Executing an evicted
     * name fails with a client_error. The log names it. Prepare it again. `0` restores the default.
     *
     * @param capacity Maximum number of cached statements
     * @return *this
     */
    Database<QB_IO_, NotifyDerived> &
    prepared_cache_capacity(std::size_t capacity) {
        storage_.set_max_size(capacity);
        return *this;
    }

    /** @brief The prepared-statement cache's bound (see `prepared_cache_capacity(std::size_t)`). */
    [[nodiscard]] std::size_t
    prepared_cache_capacity() const noexcept {
        return storage_.max_size();
    }

    /**
     * @brief What this connection has done: a snapshot, by value (Huly QB-115).
     *
     * Monotonic counts since the object was constructed -- two snapshots give a rate, and a
     * reconnect resets nothing -- plus the send-to-completion time of the last query that was
     * sent. A query is one round trip of the serial queue (`qb::pg::query_kind`); one that failed
     * before it was sent (refused locally, or drained by a disconnect) counts as a query and an
     * error. See `qb::pg::stats` for each field.
     */
    [[nodiscard]] ::qb::pg::stats
    stats() const noexcept {
        ::qb::pg::stats snapshot  = _stats;
        snapshot.prepared_hits    = storage_.hits();
        snapshot.prepared_misses  = storage_.misses();
        snapshot.prepared_evicted = static_cast<std::uint64_t>(storage_.evicted_count());
        return snapshot;
    }

    /**
     * @brief Be told of every completed query (Huly QB-115).
     *
     * @p hook receives one `qb::pg::query_info` per query, on the connection's thread, as the
     * query completes and before its own callback or awaiter sees the result: success, server
     * error, local refusal, or a failure drained by a disconnect. Keep it short; it must not drive
     * this connection (no query, no `disconnect()`). The views it receives are valid only during
     * the call, and `sql` may carry literal values: never log it raw. An exception escaping it is
     * contained and logged. An empty `std::function` -- the default -- removes it; without a hook
     * a completion costs one predictable branch.
     *
     * @param hook The callable, or an empty one to remove it
     * @return *this
     */
    Database<QB_IO_, NotifyDerived> &
    on_query_complete(std::function<void(::qb::pg::query_info const &)> hook) {
        set_hook_(_query_hook, std::move(hook));
        return *this;
    }

protected:
    /// A notify consumer could not queue a notification (`stats().notifications_dropped`).
    void
    count_notification_dropped() noexcept {
        ++_stats.notifications_dropped;
    }
    /// A notify consumer emitted a gap marker (`stats().gaps`, Huly QB-111).
    void
    count_gap() noexcept {
        ++_stats.gaps;
    }
    [[nodiscard]] liveness const &connection_liveness_(liveness_key) const noexcept; ///< receive()'s: no virtual call, no copy

public:
    /**
     * @brief Enable TCP keepalive for the connection (P1-1)
     *
     * Configures TCP keepalive parameters to detect dead connections: on the live link at once, and on every
     * link made after it, whichever connect form or reconnection run makes it -- until this is called again, or
     * a connect made while the connection is idle or down is given options that carry a keepalive of their own
     * (an interval past 0). Called before `connect()`, it is applied to the first link. The options are not
     * changed: on a ready connection, the last connect's still answer `true`.
     *
     * @param interval Seconds between keepalive probes (0 = none on the next links; the live one keeps its own)
     * @param idle Seconds of idle time before starting probes
     * @param probes Number of unanswered probes before considering dead
     */
    void
    enable_keepalive(int interval, int idle = 60, int probes = 3) {
        _keepalive = keepalive_settings{interval, idle, probes};
        ++_keepalive_asks; // asked after a connect form made earlier and not begun yet: its options do not take its place

        if (_session_live) {
            apply_keepalive_settings();
        }
    }

    /**
     * @brief A new query may only be enqueued while the connection is ready (Huly QB-917, QB-111).
     *
     * Overrides Transaction::is_connection_usable() so coroutine entry points and the callback command
     * queue fail fast -- once, with `connection is not established` -- instead of enqueuing a command
     * that could leave before the handshake, or never. qbm-pgsql REFUSES work outside `ready` (idle,
     * connecting, handshaking, reconnecting, down); qbm-redis holds it. The one exception is the
     * handshake's own queries, queued through a live `handshake_session` and the LISTEN replay.
     * `disconnect()` and the loss of a ready link leave `ready` synchronously, before the work in flight
     * fails, so a failure callback that submits again is refused too.
     */
    [[nodiscard]] bool
    is_connection_usable() const noexcept override {
        return _state == qb::io::connection_state::ready || _gate->admitting;
    }

    /**
     * @brief Check if the connection is alive (P1-1)
     *
     * Performs a lightweight check to determine if the connection
     * is still active. Uses socket error state if available.
     *
     * @return true if connection appears healthy, false otherwise
     */
    bool
    is_connection_alive() const {
        if (!_session_live) {
            return false;
        }

        // Check socket error state
        int       error_code = 0;
        socklen_t len        = sizeof(error_code);
        auto      sock_fd    = this->transport().native_handle();

        if (getsockopt(sock_fd, SOL_SOCKET, SO_ERROR,
#ifdef _WIN32
                       reinterpret_cast<char *>(&error_code),
#else
                       &error_code,
#endif
                       &len)
            < 0) {
            return false; // getsockopt failed
        }

        return error_code == 0;
    }

    /**
     * @brief Whether the SCRAM authentication was bound to the TLS channel.
     * @return true if the handshake negotiated **SCRAM-SHA-256-PLUS** with
     *         `tls-server-end-point` channel binding (only possible over TLS, when the
     *         server offers the `-PLUS` mechanism); false for plain SCRAM-SHA-256,
     *         cleartext/MD5 auth, a `trust` connection, or no link at all.
     * @details Channel binding ties the SCRAM proof to this specific TLS certificate,
     *          so even an active man-in-the-middle holding valid credentials cannot
     *          relay the authentication onto a different channel.
     */
    [[nodiscard]] bool
    used_channel_binding() const noexcept {
        return _auth && _auth->bound(); // the CURRENT link's exchange, finished and bound; none without a link (QB-1286)
    }

    /**
     * @brief Whether the backend session is currently inside a transaction block.
     * @return true if the session's last ReadyForQuery reported `T` (in a block) or `E` (failed
     *         block); false when idle (`I`), and when no session runs: its end ended its block.
     */
    [[nodiscard]] bool
    in_transaction() const noexcept override {
        return _txn_status == 'T' || _txn_status == 'E';
    }

    /// Whether the transaction block has FAILED (`E`): an ERROR inside it, or the last ReadyForQuery (Huly QB-1283).
    [[nodiscard]] bool
    hook_in_failed_transaction(hook_key) const noexcept override {
        return _txn_status == 'E';
    }

    /// Whether the last transaction block a statement ended had failed (a COMMIT answered ROLLBACK, a COMMIT that failed):
    /// each statement that ends a block sets it -- false for a COMMIT, a ROLLBACK accepted --, a BEGIN and a session's end
    /// clear it (QB-1283).
    [[nodiscard]] bool
    hook_last_transaction_failed(hook_key) const noexcept override {
        return _last_txn_failed;
    }

    /// The BEGINs of units queued and not answered (BlockBegin) (Huly QB-1283).
    void
    hook_note_block_begin(int delta, hook_key) noexcept override {
        _block_begins_queued = static_cast<unsigned>(static_cast<int>(_block_begins_queued) + delta);
    }

    [[nodiscard]] bool
    hook_block_begin_queued(hook_key) const noexcept override {
        return _block_begins_queued != 0;
    }

    [[nodiscard]] bool
    hook_block_owned(hook_key) const noexcept override {
        return _block != nullptr && _block->live();
    }

    /// The record of the block a unit of work opened, kept while that block is open (block_watch) (Huly QB-1283).
    void
    watch_block_(std::shared_ptr<detail::block_watch> const &watch) noexcept override {
        _block       = watch;
        watch->state = detail::block_watch::state_type::open;
        watch->root  = this;
    }

    /// The one rule of an abandoned block (readme/transaction.md, "One connection, one block"), reached through the
    /// record's link (block_watch::root): its BEGIN not at its turn yet is never sent and stops counting now; else its
    /// ROLLBACK takes its place in the queue now, sent at its turn while the record lives -- the block it names, chained
    /// or not --, and a hold of the streams' gate is queued behind it (queue_stream_point_()): a stream begun meanwhile
    /// waits for that answer. No memory for that ROLLBACK, the link ends, and the server ends the block with it: open, it
    /// would take in what is begun next, which nobody would commit. True when that ROLLBACK is queued (Huly QB-1283).
    [[nodiscard]] bool
    end_abandoned_block_(std::shared_ptr<detail::block_watch> const &watch) noexcept override {
        const ended_callables::call under{_ended}; // two statements queued: the first is not the last step
        return abandon_block_(watch);
    }
    [[nodiscard]] bool
    abandon_block_(std::shared_ptr<detail::block_watch> const &watch) noexcept {
        watch->abandoned = true;
        if (watch->ends_at_turn == ~std::uint64_t{0}) { // not at its turn: never armed either
            detail::give_back_begin(*this, *watch);     // not at its turn yet: never sent, it stops counting here
            return false;
        }
        if (!detail::rollback_abandoned_block(*this, watch)) {
            if (this->is_connection_usable()) // on the loop's next pass, and asks for no memory; a policy armed reconnects
                transport_client::disconnect(qb::io::async::event::disconnect_reason::handler_error);
            return false;
        }
        queue_stream_point_();
        return true;
    }

    /// The record of the block in progress, if a unit watches it: let go -- the session ended (its end `in_flight`), or a new one begins.
    void
    let_go_block_(plain_end in_flight = plain_end::none) noexcept {
        if (auto watch = std::exchange(_block, nullptr)) {
            watch->state = detail::block_watch::state_type::ended;
            watch->how   = detail::end_of_session(in_flight); // lost, or in doubt: its end sent, never answered
            watch->root  = nullptr;
        }
    }

    /// A CommandComplete of a statement of the watched block: how the block may end; a BEGIN after such an end begins
    /// another block -- the watched one ended there (a string `COMMIT; BEGIN; ...`). A COMMIT or a PREPARE TRANSACTION that
    /// ran stands, whatever tag follows it: a ROLLBACK behind it takes nothing back, nor does a COMMIT behind a PREPARE, nor the
    /// block such a BEGIN opens, whose own end the unit answers for: the first one's is kept to the ReadyForQuery.
    QB_NOINLINE QB_COLD void
    block_tag_(std::string_view tag) noexcept {
        using end_type = detail::block_watch::end_type;
        if (is_tag_(tag, "COMMIT"))
            _block->noted = _block->noted == end_type::prepared ? end_type::prepared : end_type::committed;
        else if (is_tag_(tag, "ROLLBACK"))
            _block->noted = _block->noted == end_type::none ? end_type::rolled_back : _block->noted;
        else if (is_tag_(tag, "PREPARE TRANSACTION"))
            _block->noted = end_type::prepared;
        else if ((is_tag_(tag, "BEGIN") || is_tag_(tag, "START TRANSACTION")) && _block->noted != end_type::none) {
            const auto how = _last_txn_failed ? end_type::failed : _block->noted;
            if (const auto doubt = detail::noted_doubt_of(how); doubt != plain_end::none)
                _ends_answered = ends_found{doubt, plain_end::lost};
            end_block_(how);
        }
    }

    /// A ReadyForQuery while a block is watched: its status is the server's word on that block.
    QB_NOINLINE QB_COLD void
    block_ready_(char stat) noexcept {
        using state_type = detail::block_watch::state_type;
        using end_type   = detail::block_watch::end_type;
        if (stat == 'I') {
            // Ended: by the statement the server accepted, unless that statement was answered against it -- an ERROR, or
            // a COMMIT answered ROLLBACK (last_transaction_failed()).
            end_block_(_last_txn_failed || _block->noted == end_type::none ? end_type::failed : _block->noted);
            return;
        }
        _block->state = stat == 'E' ? state_type::failed : state_type::open;
        _block->noted = end_type::none;
        _block->error.reset(); // the error kept is the one of the statement that ends the block
    }

    void
    end_block_(detail::block_watch::end_type how) noexcept {
        auto watch   = std::exchange(_block, nullptr);
        watch->state = detail::block_watch::state_type::ended;
        watch->how   = how;
        watch->root  = nullptr;
    }

    /// Whether this connection is calling back while it is not `ready` -- a drain on the stack, or a hook or a
    /// completion callback of it made while its state is not `ready` (a session that ended, or one not begun yet):
    /// `await()` then leaves error() and the result as it found them; its status is still its own record (await_frame).
    /// A hook of a live session (`on_connected`) is not (Huly QB-1283).
    [[nodiscard]] bool
    hook_calling_back(hook_key) const noexcept override {
        return _drain_depth != 0 || ((_completion_callback_depth | _hooks_told) != 0 && _state != qb::io::connection_state::ready);
    }

    /// Why an `await()` made now on this connection, that finds work queued, could never return, or null: under a
    /// completion callback of it the queue does not advance -- nothing is sent, and the drain of an ended session waits
    /// for the callback's return (no drain is ever on the stack there); under a callback the drain runs, what is still
    /// queued is told once it returns (Transaction::tell_queued_(), in place); under a handler of its read dispatch
    /// (`on_notify`, `on_notice`) nothing of this connection is read until the handler returns (Huly QB-1283).
    [[nodiscard]] char const *
    hook_refuses_await(hook_key) const noexcept override {
        if (_completion_callback_depth != 0)
            return "await() under a completion callback of its own connection would never return: the queue does not "
                   "advance under the callback -- refused";
        if (_drain_depth != 0)
            return "await() under a failure callback of its own connection's ended session would never return: what is still "
                   "queued there is failed once the callback returns -- refused";
        if (_dispatching != dispatch_state::off)
            return "await() under a handler of its own connection's read dispatch would never return: nothing of the "
                   "connection is read until the handler returns -- refused";
        return nullptr;
    }

    /**
     * @brief Value of a server `ParameterStatus` report (libpq `PQparameterStatus`).
     * @param key e.g. "server_version", "server_encoding", "client_encoding", "TimeZone",
     *        "integer_datetimes", "standard_conforming_strings", "application_name".
     * @return The reported value, or std::nullopt if the server never sent that key.
     *         The view is valid while this connection is alive.
     */
    [[nodiscard]] std::optional<std::string_view>
    parameter_status(std::string_view key) const {
        const auto it = server_params_.find(std::string(key));
        if (it == server_params_.end())
            return std::nullopt;
        return std::string_view{it->second};
    }

    /**
     * @brief Backend process id captured at connect (BackendKeyData); libpq `PQbackendPID`.
     * @return The server-side backend PID, or 0 if not connected.
     */
    [[nodiscard]] int
    backend_pid() const noexcept {
        return static_cast<int>(serverPid_);
    }

    /**
     * @brief Did this connection authenticate with SCRAM-SHA-256, mutual auth included?
     * @return `true` only if the handshake ran a SASL/SCRAM-SHA-256 exchange **and** the
     *         server's `AuthenticationSASLFinal` ServerSignature (`v=`) verified.
     *
     * The negotiated method is chosen entirely by the server (`pg_hba.conf`) and is otherwise
     * invisible to the caller, so a downgrade — a server that starts asking for cleartext or
     * MD5, or a client change that stops running SASL — produces a perfectly working connection
     * and no observable difference at all. This is the observable: it is the same flag the
     * mutual-auth gate in `on_authentication` uses to decide whether `AuthenticationOk` may be
     * trusted, so it is `true` exactly when a real SCRAM exchange completed *and* the peer
     * proved it knew the password.
     *
     * Read-only; per link: the exchange is made with a link and ends where the link ends (lost, refused,
     * disconnected, an attempt that failed), so this describes the CURRENT link's and is false with no link.
     */
    [[nodiscard]] bool
    scram_authenticated() const noexcept {
        return _auth && _auth->state == auth_exchange::step::finished; // the CURRENT link's exchange (Huly QB-1286)
    }

    /**
     * @brief Server version as a libpq-style integer (`PQserverVersion`): 16.2 -> 160002,
     *        9.6.24 -> 90624. Returns 0 if the `server_version` parameter is unknown.
     */
    [[nodiscard]] int
    server_version() const {
        const auto it = server_params_.find("server_version");
        if (it == server_params_.end())
            return 0;
        // Faithful, locale-free replacement for sscanf("%d.%d.%d"): n is the count of
        // dot-separated integer fields actually parsed (major required, minor/patch
        // optional, scan stops at the first missing field), exactly like sscanf's return.
        int                    major = 0, minor = 0, patch = 0, n = 0;
        const std::string_view sv  = it->second;
        std::size_t            pos = 0, used = 0;
        if (const auto a = qb::to_number_prefix<int>(sv.substr(pos), &used)) {
            major = *a;
            pos += used;
            n = 1;
            if (pos < sv.size() && sv[pos] == '.') {
                ++pos;
                if (const auto b = qb::to_number_prefix<int>(sv.substr(pos), &used)) {
                    minor = *b;
                    pos += used;
                    n = 2;
                    if (pos < sv.size() && sv[pos] == '.') {
                        ++pos;
                        if (const auto c = qb::to_number_prefix<int>(sv.substr(pos), &used)) {
                            patch = *c;
                            n     = 3;
                        }
                    }
                }
            }
        }
        if (n >= 2 && major >= 10)
            return major * 10000 + minor; // modern scheme: major.minor
        if (n >= 3)
            return major * 10000 + minor * 100 + patch; // legacy (< 10): major.minor.patch
        if (n >= 1)
            return major * 10000;
        return 0;
    }

    /**
     * @brief Stream the result of a `COPY … TO STDOUT` to a sink (coroutine).
     *
     * Runs @p sql (which must be a `COPY <table-or-query> TO STDOUT [...]`) and delivers
     * each `CopyData` payload to @p sink **as it arrives** — the rows are never buffered
     * in a result set, so arbitrarily large exports stream in constant memory. The
     * payload bytes are the COPY wire bytes in the requested format (text/CSV: one row
     * per chunk ending in `\n`; binary: opaque framed chunks). The `string_view` is valid
     * only for the duration of the call; copy what you need.
     * Only one COPY operation may be active on a connection. An overlapping `copy_in`
     * or `copy_out` returns a failed reply without sending its SQL or invoking its
     * callback; retry it after the first COPY has completed.
     *
     * @param sql  A `COPY … TO STDOUT` statement.
     * @param sink Invoked once per `CopyData` chunk.
     * @return `Reply<resultset>` — `ok()` on success (the result set is empty; the data
     *         went to @p sink), or the server error.
     *
     * @code
     * std::string out;
     * co_await db.copy_out("COPY users TO STDOUT (FORMAT csv)",
     *                      [&](std::string_view chunk){ out.append(chunk); });
     * @endcode
     */
    [[nodiscard]] qb::io::async::task<qb::pg::Reply<resultset>>
    copy_out(std::string sql, std::function<void(std::string_view)> sink) {
        if (_copy_operation)
            co_return ::qb::pg::Reply<resultset>::failure(error::client_error{"another COPY is active on this connection"});
        auto owner  = std::make_shared<CopyOperation>();
        owner->sink = std::make_shared<detail::kept_hook<std::function<void(std::string_view)>>>(std::move(sink));
        // A destroyed awaiting frame may own the sink's captures. Detach it now,
        // while the command keeps the reservation until its query callback runs.
        const held_by_frame<typename CopyOperation::sink_hook> guard{_ended, _alive, owner->sink};
        co_return co_await execute_copy(std::move(sql), owner);
    }

    /**
     * @brief Bulk-load via `COPY … FROM STDIN` from a streaming source (coroutine).
     *
     * Runs @p sql (a `COPY <table> FROM STDIN [...]`) and feeds the server the bytes
     * produced by @p source: it is called repeatedly and each returned chunk is sent as
     * a `CopyData` message until it returns `std::nullopt`, then `CopyDone` ends the load.
     * The chunk bytes must be in the COPY wire format the statement selects (text/CSV:
     * complete rows ending in `\n`; binary: the framed binary stream). A chunk does not
     * have to align to row boundaries for text/CSV — the server reassembles the stream.
     * If @p source throws, the COPY is aborted with `CopyFail` and the reply is an error.
     * An overlapping COPY returns a failed reply without reading @p source. If
     * the awaiting coroutine is destroyed, its callback is detached while the
     * command keeps the connection's COPY reservation until it finishes.
     *
     * @return `Reply<resultset>` — `ok()` on success (`COPY n` rows loaded), else the error.
     *
     * @code
     * co_await db.copy_in("COPY t (id, v) FROM STDIN",
     *     [&]() -> std::optional<std::string> { return next_line(); });   // nullopt to finish
     * @endcode
     */
    [[nodiscard]] qb::io::async::task<qb::pg::Reply<resultset>>
    copy_in(std::string sql, std::function<std::optional<std::string>()> source) {
        if (_copy_operation)
            co_return ::qb::pg::Reply<resultset>::failure(error::client_error{"another COPY is active on this connection"});
        auto owner    = std::make_shared<CopyOperation>();
        owner->source = std::make_shared<detail::kept_hook<std::function<std::optional<std::string>()>>>(std::move(source));
        const held_by_frame<typename CopyOperation::source_hook> guard{_ended, _alive, owner->source};
        co_return co_await execute_copy(std::move(sql), owner);
    }

    /** @brief `COPY … FROM STDIN` convenience: send the whole payload in one shot. */
    [[nodiscard]] qb::io::async::task<qb::pg::Reply<resultset>>
    copy_in(std::string sql, std::string data) {
        co_return co_await copy_in(std::move(sql), [d = std::move(data), sent = false]() mutable -> std::optional<std::string> {
            if (sent)
                return std::nullopt;
            sent = true;
            return std::move(d);
        });
    }

    /**
     * @brief Stream a large query result row-by-row via a server-side cursor (coroutine).
     *
     * Runs @p sql through a server-side `CURSOR`, fetching @p batch_size rows per round
     * trip and invoking @p on_row for each row **as the batches arrive** — only one batch
     * is ever held in memory, so an arbitrarily large result set is processed in constant
     * memory (a plain `query()` buffers the whole result set).
     *
     * Cursors require a transaction: in the caller's, only the cursor is declared and closed; else `query_stream` opens
     * its own (`BEGIN` … `COMMIT`, `ROLLBACK` on failure), shared by overlapping streams, ended by the last one out; a
     * *server* error in one aborts it for all. If @p on_row throws, that stream stops, its cursor is closed and the
     * exception is rethrown -- after the block's `ROLLBACK` was answered when the stream is the last one out of the
     * streams' block, BEFORE it when other streams are still in that block: it is marked failed, and the last one to
     * leave rolls it back. What @p on_row returns is ignored.
     *
     * Rules of one connection (readme/transaction.md, "One connection, one block"): (1) one session, one block -- while
     * it is open EVERY statement of the connection runs in it, whoever queued it; a write that must not share a
     * stream's end goes on another connection. (2) The library manages a unit's block and the streams'. (3) Abandoned
     * -- a unit's frame or the LAST stream of the block destroyed: its BEGIN not at its turn is never sent; else its
     * ROLLBACK takes its place in the queue then, sent at its turn while the block its record names then lives -- ahead
     * of it runs in the block, behind it outside, unless the server refuses it --; a stream begun meanwhile waits for its
     * answer. (4) Entered -- a unit is refused in a managed block, a stream is its guest, a begin() is NOT refused: that
     * block's end then ends what its caller takes for its block.
     *
     * A stream knows the block its cursor lives in: nothing of it (DECLARE, FETCH, CLOSE, the last one out's COMMIT or
     * ROLLBACK, a destroyed frame's ROLLBACK) is sent once the client reads that block as ended -- its count of block
     * ends moved, or the record of the streams' own block ended --; a DECLARE or FETCH not sent fails the stream with
     * 34000, no server fields; the rest is dropped. A cursor closed under it while its block lives is the server's
     * 34000. Not seen, later in a string: `ROLLBACK AND CHAIN`, and for a guest `ROLLBACK` then `BEGIN` -- the next
     * FETCH then fails the new block (34000), a COMMIT or ROLLBACK of the streams ends it (Huly QB-1283).
     *
     * @param sql        The query to stream (a `SELECT`, typically).
     * @param batch_size Rows per `FETCH` (clamped to ≥ 1).
     * @param on_row     Invoked per row with a `row` view valid only during the call.
     * @return `Reply<void>` — `ok()` once the whole result streamed, else the server error, the client's 34000 when the
     *         stream's block ended before it, or -- the connection down -- the refusal every statement gets then. A @p sql
     *         that holds a null byte is refused with a `client_error`, and nothing is sent (Huly QB-1284).
     *
     * @code
     * std::uint64_t n = 0;
     * co_await db.query_stream("SELECT * FROM huge", 1000, [&](auto row){ ++n; });
     * @endcode
     */
    template <typename RowFn>
    [[nodiscard]] qb::io::async::task<qb::pg::Reply<void>>
    query_stream(std::string sql, std::size_t batch_size, RowFn on_row) {
        if (batch_size == 0)
            batch_size = 1;
        // The caller's text, read before a block is opened for it: its DECLARE could not be sent, and would count the
        // offset from its own first letter (Huly QB-1284).
        if (const auto unsendable = message::null_byte_in(sql, "the query"); !unsendable.empty()) [[unlikely]]
            co_return qb::pg::Reply<void>::failure(error::client_error{unsendable});

        // What the frame reads after a resumption is held by value: the connection's liveness, the streams' shared state.
        // A frame resumed after its connection's destruction touches nothing of it and is told the refusal every statement
        // gets then, pg_not_connected_error() -- as a stream begun while the gate is held is, should the session end
        // meanwhile. Such a stream waits: never a BEGIN into a block being ended, never its guest (Huly QB-1283).
        const auto alive   = _alive;
        const auto streams = _streams;
        while (streams->holds != 0)
            co_await stream_end_awaiter{streams};
        if (alive.finished())
            co_return qb::pg::Reply<void>::failure(detail::pg_not_connected_error());

        // Who owns the transaction is decided HERE, synchronously, before any statement of this stream is queued:
        // `in_transaction()` mirrors the last ReadyForQuery, so a second stream starting while the first is still
        // suspended on its own BEGIN reads 'I' and would send a second BEGIN (PostgreSQL warns 25001, and the first
        // COMMIT ends the block under the other, whose next FETCH dies). `streams->block` is the synchronous mirror of
        // the streams' own block (commands are enqueued in co_await order): its BEGIN queued, or answered as opening
        // the block, a stream joins it -- a seat in its record. A record whose BEGIN found a block open, or whose block
        // the connection has seen end, is no block of the streams: its streams are guests holding no seat, and a
        // stream begun then opens a block of its own or finds one open (Huly QB-1283).
        std::shared_ptr<detail::block_watch> mine;
        if (auto const &b = streams->block;
            b && !b->not_opened && (b->ends_at_turn == ~std::uint64_t{0} || b->ends_at_turn == block_ends_now()))
            mine = b;
        const bool caller_owns_txn = !mine && in_transaction();
        const bool opens_txn       = !mine && !caller_owns_txn;
        if (opens_txn) {
            streams->failed = false;
            streams->block  = std::make_shared<detail::block_watch>();
            mine            = streams->block;
        }
        bool registered = mine != nullptr; // holds a seat in the streams' block
        bool closing    = false;           // this frame ends that block: the last one out, holding the gate
        if (registered)
            ++mine->seats;
        // The block this stream's cursor lives in, its own fact: the streams' block (its count at its BEGIN's turn, its
        // record) or the one found open here (its count now); each statement of it, a detail::stream_statement().
        std::shared_ptr<detail::block_watch> known = mine;
        if (!known) {
            known               = std::make_shared<detail::block_watch>();
            known->ends_at_turn = block_ends_now();
        }
        // What this stream holds is let go even if its frame is destroyed mid-co_await (a caller's deadline, a lost
        // when_any); the normal paths clear both flags, and a frame that returns early -- its BEGIN failed -- lets its seat
        // go here too. The last seat gone, the streams' block is abandoned: the one rule of an abandoned block, a unit's
        // too, reached through the record's link (end_abandoned_block_(), block_watch::root) -- a record whose BEGIN went
        // without opening a block, or whose block ended, is no longer linked, and nothing is queued for it. The guard
        // touches the streams' shared state and, through that link only, the connection: a frame that outlives its
        // connection touches nothing of it. The last one out's hold is given back here; the rule holds its own: each hold
        // has one owner, which gives it back once (Huly QB-1283).
        auto txn_guard = qb::scope_guard([streams, &mine, &registered, &closing] {
            const bool held = registered || closing;
            if (registered)
                --mine->seats;
            if (held && mine->seats == 0 && streams->block == mine) {
                auto block = std::exchange(streams->block, nullptr);
                if (block->root != nullptr) // the connection holds something of it: the rule, through the link
                    (void) block->root->end_abandoned_block_(block);
            }
            if (closing) // the last one out's hold; the gate stays up while the rule's point holds it
                streams->give_back();
        });

        // Unique per stream on this connection — see `_stream_cursor_seq`. The name is built from
        // an internal counter only (never from caller input), so it stays a valid, unquoted SQL
        // identifier and carries no injection surface.
        const std::string cursor      = "qb_stream_cursor_" + std::to_string(_stream_cursor_seq++);
        const std::string declare_sql = "DECLARE " + cursor + " CURSOR FOR " + sql;
        const std::string fetch_sql   = "FETCH " + std::to_string(batch_size) + " FROM " + cursor;
        const std::string close_sql   = "CLOSE " + cursor;
        // After a resumption, the connection only through its liveness (detail::while_alive()): gone, nothing is read.
        auto statement = [this, alive](std::string const &q, std::shared_ptr<detail::block_watch> const &block) {
            return detail::while_alive<resultset>(alive, [&] { return detail::stream_statement(*this, q, block); });
        };
        auto sync = [this, alive] {
            return detail::while_alive<void>(alive, [this] { return detail::sync_point(*this); });
        };
        if (opens_txn) {
            auto b = co_await detail::begin_watched(*this, transaction_mode{}, mine); // the record of the block it opens
            if (mine->not_opened && streams->block == mine)
                streams->block.reset(); // its BEGIN found a block open: its streams are that block's guests, no seat held
            if (!b.ok()) {
                // The failure, for a stream that joined behind it; a block its string opened, then failed: the guard's rule.
                if (streams->block == mine)
                    streams->failed = true;
                co_return qb::pg::Reply<void>::failure(detail::resumed_error(alive, std::move(b).error()));
            }
        }

        bool                    failed      = false;
        bool                    declared    = false;
        bool                    cursor_gone = false; // a 34000 answered: no CLOSE follows
        qb::pg::error::db_error err{"unknown error"};
        std::exception_ptr      user_exc;
        std::uint64_t           delivered = 0; // rows handed to on_row
        // A statement of the stream not sent -- the block its cursor lives in ended, as the client saw: SQLSTATE 34000 as
        // 3.3.0's (the cursor does not exist), severity ERROR, no server fields, the client's own words (Huly QB-1283).
        auto not_sent = [&]() {
            return err.code == "34000" && err.server_fields() == nullptr;
        };
        auto told_block_end = [&]() {
            return qb::pg::error::db_error{
                "query_stream: the block of this stream's cursor \"" + cursor
                    + "\" ended before the stream did -- nothing more of the stream was sent; " + std::to_string(delivered)
                    + " row(s) delivered",
                "ERROR",
                "34000",
                {}
            };
        };

        auto declare_reply = co_await statement(declare_sql, known);
        if (declare_reply.ok()) {
            declared = true;
        } else {
            err    = std::move(declare_reply).error();
            failed = true;
            if (not_sent())
                err = told_block_end();
        }

        if (declared) {
            for (;;) {
                auto batch = co_await statement(fetch_sql, known);
                if (!batch.ok()) {
                    err    = std::move(batch).error();
                    failed = true;
                    // The server's 34000 (CLOSE ALL, ROLLBACK TO past the DECLARE) or the block's end seen: no CLOSE after.
                    cursor_gone = err.code == "34000";
                    if (not_sent())
                        err = told_block_end();
                    break;
                }
                const auto       &rs = batch.result();
                const std::size_t n  = rs.size();
                try {
                    for (const auto &r : rs) {
                        on_row(r);
                        ++delivered;
                    }
                } catch (...) {
                    user_exc = std::current_exception();
                    failed   = true;
                }
                if (user_exc || n < batch_size)
                    break; // user threw, or short batch -> cursor exhausted
            }
            if (!cursor_gone)
                (void) co_await statement(close_sql, known); // best-effort; dropped once its block ended
        }

        if (registered) {
            registered     = false;
            const bool own = !mine->not_opened && streams->block == mine; // opened by its BEGIN, no block begun since
            if (failed && own)
                streams->failed = true;
            if (--mine->seats == 0 && own) {
                // Last one out ends the shared block. The seat is dropped and a hold of the gate taken in the same step, and held
                // until that end is answered: a stream starting in that window waits for it, then opens a block of its own --
                // never declaring its cursor into a block that is being ended, nor sending a BEGIN ahead of its COMMIT (QB-1283).
                closing = true;
                streams->take();
                // Read in the step that ends their seats: no stream of another block can begin -- and reset it -- before this ends (QB-1283).
                const bool streams_failed = streams->failed;
                // Every statement answered (at once: nothing queued): THIS block's record decides -- open: COMMIT, or ROLLBACK (QB-1283).
                auto block = mine;
                if (!alive.alive() || !idle_connection_())
                    (void) co_await sync();
                if (block->state == detail::block_watch::state_type::failed || (block->live() && streams_failed)) {
                    (void) co_await statement("ROLLBACK", block);
                } else if (block->live()) {
                    auto c = co_await statement("COMMIT", block);
                    if (!c.ok()) {
                        err    = std::move(c).error();
                        failed = !not_sent(); // not sent: the client read the block as ended before its turn
                        if (!failed && block->chained == detail::block_watch::end_type::rolled_back) {
                            failed = true; // undone, another chained to it: the rows were read, their block is gone (Huly QB-1284)
                            err    = told_block_end();
                        }
                        (void) co_await sync(); // the COMMIT's ReadyForQuery decides: E, ROLLBACK; I, the server ended it: nothing
                        if (block->live())
                            (void) co_await statement("ROLLBACK", block);
                    }
                } else if (block->how != detail::block_watch::end_type::committed && !failed) { // ended otherwise: never ok
                    failed = true; // its session's end: the refusal, or its outcome unknown; another's end: its COMMIT not sent
                    err    = detail::lost_block_failure(detail::session_end_of(block->how)).value_or(told_block_end());
                }
                if (streams->block == block)
                    streams->block.reset(); // this block's record, and no other's
                closing = false;
                streams->give_back();
            }
        }

        if (user_exc)
            std::rethrow_exception(user_exc);
        if (failed)
            co_return qb::pg::Reply<void>::failure(detail::resumed_error(alive, std::move(err)));
        co_return qb::pg::Reply<void>::success();
    }

    /**
     * @brief Request cancellation of the query currently running on this connection.
     *
     * Sends a PostgreSQL CancelRequest out-of-band on a short-lived SEPARATE
     * connection, using the backend process id + secret key captured at connect time
     * (BackendKeyData). The server aborts the in-flight query on the main connection,
     * which surfaces to the awaiting caller as an error with SQLSTATE 57014
     * (`sqlstate::query_canceled`). Mirrors libpq's `PQcancel`: a synchronous,
     * best-effort control op (the request packet is 16 bytes, no reply).
     *
     * @return true if the CancelRequest was delivered; false if no backend key is
     *         known yet (never connected) or the out-of-band socket failed. A false
     *         return only means the request could not be sent — not that the query
     *         survived.
     *
     * @note The cancel connection is plaintext even when the main connection is SSL
     *       (the request carries no secret beyond the per-connection cancel key). A
     *       server that mandates SSL on every connection will reject it: `cancel_async()`
     *       negotiates TLS for a secure database, and blocks nothing (Huly QB-113).
     */
    bool
    cancel() {
        if (serverPid_ == 0)
            return false; // never received BackendKeyData -> nothing to cancel

        const auto pkt = cancel_request_packet();

        // cancel() is synchronous (like libpq's PQcancel) and is typically fired from a
        // timer ON the event loop, so the blocking connect+send must NOT stall the loop
        // for the full connect_timeout: `cancel_connect_budget()` caps it at 2 s. The
        // non-blocking form of the same request is `cancel_async()` (Huly QB-113).
        const qb::duration t_out = cancel_connect_budget();

        // Plain TCP / unix socket to the same endpoint (scheme resolved by tcp::socket;
        // an ssl:// endpoint connects plaintext here — the TLS layer is skipped).
        qb::io::tcp::socket sock;
        if (sock.connect(server_uri_(), t_out) != 0)
            return false;
        const int n = qb::io::socket::send_n(sock.native_handle(), pkt.data(), static_cast<int>(pkt.size()), t_out);
        sock.disconnect();
        return n == static_cast<int>(pkt.size());
    }

    /**
     * @brief Request cancellation of the running query WITHOUT blocking the event loop
     *        (Huly QB-113): the same out-of-band CancelRequest as `cancel()`, driven by the async
     *        connector the session itself connects through -- TLS included.
     *
     * The cancel connection is opened by `qb::io::async::tcp::connect` (a plain database) or by
     * the STARTTLS connector with `postgres_ssl_negotiator` (a secure database: SSLRequest, the
     * server's `'S'`, the TLS handshake, exactly like the session), the coroutine suspended
     * meanwhile so every other actor on the core keeps running; then the 16 bytes are written
     * non-blocking and the socket closed. A secure database therefore reaches a `hostssl`-only
     * server, which rejects `cancel()`'s plaintext request, and NEVER falls back to plaintext: a
     * server that declines SSL on the cancel connection fails the cancel, the rule the session's
     * own connect applies. The connect budget is `cancel()`'s (`connect_timeout` capped at 2 s).
     *
     * Same verdict as `cancel()`: `sqlstate::query_canceled` (57014) on the awaiting caller when
     * the server acts on it; the connection survives.
     *
     * @return `true` if the CancelRequest was delivered; `false` if no backend key is known yet
     *         (never connected), the cancel connection failed (unreachable, TLS declined or
     *         failed, budget exhausted), or the write failed. A `false` only means the request
     *         could not be sent -- not that the query survived.
     */
    [[nodiscard]] qb::io::async::task<bool>
    cancel_async() {
        if (serverPid_ == 0)
            co_return false; // never received BackendKeyData -> nothing to cancel

        const auto         pkt   = cancel_request_packet();
        const qb::duration t_out = cancel_connect_budget();
        using transport_sock     = std::remove_cvref_t<typename QB_IO_::transport_io_type>;

        // The connector hands the coroutine the ready socket -- closed when the connect, the
        // SSLRequest exchange or the TLS handshake failed -- through the generic callback bridge. The
        // step reads the database's options itself (URI; TLS context when secure); nothing of `this` after.
        auto sock = co_await qb::io::async::async_awaiter<transport_sock>([this, t_out](std::function<void(transport_sock)> complete) {
            const qb::io::uri uri     = server_uri_();
            auto              deliver = [complete](transport_sock &&s) mutable {
                complete(std::move(s));
            };
            if constexpr (transport_sock::is_secure()) {
#ifdef QB_HAS_SSL
                auto tls = make_client_tls_context();
                if (!tls.ok()) {
                    complete(transport_sock{}); // the session's rule: fail CLOSED on a bad CA/cert/key path
                    return;
                }
                transport_sock s{std::move(tls)};
                qb::io::async::tcp::starttls_connect<transport_sock, postgres_ssl_negotiator>(std::move(s), uri, std::move(deliver), t_out);
#else
                complete(transport_sock{});
#endif
            } else {
                qb::io::async::tcp::connect<transport_sock>(uri, std::move(deliver), t_out);
            }
        });
        if (!sock.is_open())
            co_return false;

        // 16 bytes on a fresh socket go out at once; a would-block (or a TLS layer wanting I/O,
        // which `ssl::socket::write` reports as 0) parks the coroutine on the socket's readiness,
        // never the loop.
        std::size_t sent = 0;
        for (int spins = 0; sent < pkt.size() && spins < 64; ++spins) {
            const int n = sock.write(pkt.data() + sent, pkt.size() - sent);
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0) {
                const int err = qb::io::socket::get_last_errno();
#ifdef _WIN32
                if (err != QB_WINDOWS_WOULDBLOCK_ERROR && !qb::io::socket_no_error(err))
                    break;
#else
                if (!qb::io::socket_no_error(err))
                    break;
#endif
            }
            int events = EV_WRITE; // A plain would-block write needs output capacity, not input.
            if constexpr (transport_sock::is_secure()) {
                events = EV_READ | EV_WRITE; // Preserve custom transports without native TLS state.
#ifdef QB_HAS_SSL
                if constexpr (requires { SSL_want_read(sock.ssl_handle()); }) {
                    const auto *ssl = sock.ssl_handle();
                    // A TLS write can need peer input; watching the writable TCP fd then spins.
                    events = ssl && SSL_want_read(ssl) ? EV_READ : EV_WRITE;
                }
#endif
            }
            co_await qb::io::async::wait_for_io(sock.native_handle(), events);
        }
        sock.disconnect();
        co_return sent == pkt.size();
    }

private:
    /**
     * @brief Serial number handed to the next `query_stream()` cursor on this connection.
     * @details The cursor name used to be the fixed literal `qb_stream_cursor`, which silently made
     *          `query_stream` a once-at-a-time API: two streams interleaving on the same `Database`
     *          — or one started from inside another's `on_row` — issued a second
     *          `DECLARE qb_stream_cursor`, and PostgreSQL rejected it with an opaque
     *          "cursor already exists". Nothing documented that restriction. Naming each cursor
     *          after this counter removes it; the single-stream case is byte-identical apart from
     *          the suffix. Per-connection and only touched from the connection's own thread, so no
     *          synchronisation is needed (and none of the rest of `Database` has any).
     */
    std::uint64_t _stream_cursor_seq{0};

    /**
     * @brief Bookkeeping for the transaction `query_stream()` opens to hold its cursors.
     * @details A server-side cursor only lives inside a transaction, so a stream started on an idle
     *          connection issues its own `BEGIN` … `COMMIT`. `in_transaction()` cannot decide who
     *          owns that block: it mirrors the last ReadyForQuery, so a stream starting while
     *          another is still suspended on its `BEGIN` reads 'I' and opens a *second* one —
     *          PostgreSQL warns 25001 and keeps the single session transaction, and then the first
     *          COMMIT to run ends it under every other stream, killing their cursors. The streams'
     *          state (`stream_gate`) is the synchronous mirror of that block, exact because commands
     *          are enqueued in `co_await` order. Only touched from the connection's thread.
     */
    /// What the streams share with their frames, which may outlive the connection: a frame (query_stream()) holds it by
    /// value, and reaches the connection only while its liveness says it lives (Huly QB-1283). `block`: the record of the
    /// streams' own block, its `seats` the streams sharing it; none -- or a record whose BEGIN found a block open, or whose
    /// block ended -- is no block of theirs, and a live in_transaction() there is a block a stream is the guest of.
    /// `failed`: a stream of that block failed, so its last one out sends ROLLBACK. The gate is a COUNT of holds: one
    /// taken by the last one out while it ends the streams' block, one by each point the rule of an abandoned block
    /// queues behind that block's ROLLBACK (queue_stream_point_()); each hold has one owner, which gives it back once
    /// (give_back()); at zero the waiters go. The session's end lets the waiters go -- each refused as a statement
    /// queued after that end is -- and gives no hold back: it drains or resumes every holder, which then gives its own.
    /// The connection's destruction forgets the holds and the waiters, lets none go. Waiters resume from the scheduler.
    struct stream_gate {
        std::vector<std::coroutine_handle<>> waiters;
        std::shared_ptr<detail::block_watch> block; ///< the record of the block the streams opened, while it is theirs
        std::uint32_t                        holds  = 0;
        bool                                 failed = false;

        void
        take() noexcept {
            ++holds;
        }
        void
        give_back() noexcept {
            if (holds != 0 && --holds == 0) // zero before a give-back only after forget(): nothing to give back to
                let_go();
        }
        void
        end_session() noexcept {
            // No hold given back here: the rule's point gives its own back as it is drained, the last one out when it is resumed.
            let_go();
        }
        void
        forget() noexcept { // the connection destroyed: nothing is given back to it, and no waiter is let go into it
            holds = 0;
            waiters.clear();
        }
        void
        let_go() noexcept {
            for (const auto waiter : std::exchange(waiters, {}))
                qb::io::async::schedule_via_current(waiter);
        }
    };
    std::shared_ptr<stream_gate> _streams{std::make_shared<stream_gate>()};

    /// Suspends a stream begun while the gate is held, until it is let go (stream_gate::let_go()). Neither copyable nor
    /// movable: its place in the list is its own; a frame destroyed while it waits leaves the list (Huly QB-1283).
    struct stream_end_awaiter {
        std::shared_ptr<stream_gate> _gate;
        std::coroutine_handle<>      _self;

        explicit stream_end_awaiter(std::shared_ptr<stream_gate> gate) noexcept
            : _gate(std::move(gate)) {}
        stream_end_awaiter(stream_end_awaiter const &)            = delete;
        stream_end_awaiter(stream_end_awaiter &&)                 = delete;
        stream_end_awaiter &operator=(stream_end_awaiter const &) = delete;
        stream_end_awaiter &operator=(stream_end_awaiter &&)      = delete;

        ~stream_end_awaiter() {
            if (_self)
                std::erase(_gate->waiters, _self); // a frame destroyed while it waits is never resumed
        }

        bool
        await_ready() const noexcept {
            return _gate->holds == 0;
        }

        bool
        await_suspend(std::coroutine_handle<> h) {
            qb::io::async::track_suspension(h, "pgsql stream block end");
            _self = h;
            _gate->waiters.push_back(h);
            return true;
        }

        void
        await_resume() noexcept {
            _self = {}; // resumed: its place in the list was taken
        }
    };

    /// The point behind an abandoned block's ROLLBACK (end_abandoned_block_()): a hold of the streams' gate, owned by the
    /// point once it is queued -- given back when every statement queued before it has had its answer, that ROLLBACK's
    /// included, reached or drained by the session's end (SyncPoint) --, and given back here if it is not (the session not
    /// live, an allocation failure): once. A stream begun then is told its block ended before it did (Huly QB-1283).
    void
    queue_stream_point_() noexcept {
        _streams->take();
        std::unique_ptr<detail::Transaction> point;
        try {
            if (_session_live)
                point.reset(new detail::SyncPoint(this, [streams = _streams](detail::Transaction &) { streams->give_back(); }));
        } catch (...) {
        }
        if (!point)
            return _streams->give_back();
        try {
            this->push_transaction(std::move(point));
        } catch (...) {
            _streams->give_back(); // the point was taken back: it ran nothing (push_threw_())
        }
    }

    /// The server's address for qb-io, wherever the client dials it: a Unix socket is `unix` there, however the options
    /// spell it; they keep what the program wrote (Huly QB-1283).
    [[nodiscard]] qb::io::uri
    server_uri_() const {
        return qb::io::uri{(detail::unix_socket(conn_opts_.schema) ? "unix" : conn_opts_.schema) + "://" + conn_opts_.uri};
    }

    struct keepalive_settings {
        int interval, idle, probes;

        bool operator==(keepalive_settings const &) const = default;
    };
    /// What enable_keepalive() asked for, unless options taken since carry a keepalive; none: the options' own. Kept apart
    /// from them, which stay as they were given: options_differ_() compares with them (Huly QB-1283).
    std::optional<keepalive_settings> _keepalive;
    std::uint64_t                     _keepalive_asks = 0; ///< how many times enable_keepalive() was called

    /// The options of a connect that was given some, installed as its lifecycle begins: they change places with the
    /// connection's, which `given` holds from here. The keepalive asked for last is the links': options that carry one take
    /// the place of enable_keepalive()'s unless it was called after the call that carries them was made, a string or
    /// options without one leave it. Nothing here asks for memory: a lifecycle that has begun has its options.
    void
    take_options_(given_options &given) noexcept {
        static_assert(std::is_nothrow_swappable_v<connection_options>, "the options of a lifecycle that has begun are installed");
        std::swap(conn_opts_, given.options);
        if (conn_opts_.keepalive_interval > 0 && given.keepalive_asks == _keepalive_asks)
            _keepalive.reset();
    }

    /**
     * @brief Apply keepalive settings to the socket (P1-1)
     */
    void
    apply_keepalive_settings() {
        const auto keepalive =
            _keepalive.value_or(keepalive_settings{conn_opts_.keepalive_interval, conn_opts_.keepalive_idle, conn_opts_.keepalive_probes});
        if (keepalive.interval <= 0) {
            return; // Keepalive disabled
        }

        auto sock_fd = this->transport().native_handle();
#ifdef _WIN32
        if (sock_fd == INVALID_SOCKET) {
            return;
        }
#else
        if (sock_fd < 0) {
            return;
        }
#endif

        // Enable TCP keepalive (Winsock: option value is const char*)
        int optval = 1;
        if (setsockopt(sock_fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char *>(&optval), static_cast<int>(sizeof(optval))) < 0) {
            QB_LOG_WARN("[pgsql] Failed to enable TCP keepalive");
            return;
        }

#ifdef TCP_KEEPIDLE
        // Seconds idle before probing (Linux)
        optval = keepalive.idle;
        setsockopt(sock_fd, IPPROTO_TCP, TCP_KEEPIDLE, reinterpret_cast<const char *>(&optval), static_cast<int>(sizeof(optval)));
#endif

#ifdef TCP_KEEPINTVL
        // Seconds between probes (Linux)
        optval = keepalive.interval;
        setsockopt(sock_fd, IPPROTO_TCP, TCP_KEEPINTVL, reinterpret_cast<const char *>(&optval), static_cast<int>(sizeof(optval)));
#endif

#ifdef TCP_KEEPCNT
        // Number of probes (Linux)
        optval = keepalive.probes;
        setsockopt(sock_fd, IPPROTO_TCP, TCP_KEEPCNT, reinterpret_cast<const char *>(&optval), static_cast<int>(sizeof(optval)));
#endif

        QB_LOG_INFO("[pgsql] TCP keepalive enabled: idle=" << keepalive.idle << "s, interval=" << keepalive.interval
                                                           << "s, probes=" << keepalive.probes);
    }

public:
    /**
     * @brief Message handler callback
     *
     * Called by the protocol handler when a complete message is received.
     * Routes the message to the appropriate handler method based on its tag.
     * This is a key part of the event-driven architecture of the client.
     *
     * @param msg Protocol message to be processed
     */
    void
    on(typename pg_protocol::message msg) {
        const ended_callables::frame under{_ended}; // what ends under it ends once it is over
        // The read dispatch of this connection is on the stack from here: a refusal whose callback throws under it
        // sends nothing more (process_query()). An exception that leaves through here ends the link -- qb-io ends a
        // connection whose handler throws.
        const auto outer    = std::exchange(_dispatching, dispatch_state::on);
        auto       dispatch = qb::scope_guard([this, outer] { _dispatching = outer; });
        _stats.bytes_received += static_cast<std::uint64_t>(msg->buffer_size());
        // The session is over -- its end recorded (note_session_end_()) -- and its link not dropped yet: disconnect() fails
        // the work in flight before it drops the link, and a failure callback that runs the loop reads what the server
        // still sends. Nothing of it is the session's, nor the connection's word: read, and dropped (Huly QB-1283).
        if (!_session_live && !startup_pending_()) [[unlikely]] {
            QB_LOG_DEBUG("[pgsql] a message read after the session ended: dropped");
            return;
        }
        // libpq's rule on a start-up (Huly QB-1286): before AuthenticationOk, only an authentication request, an ErrorResponse
        // or a NegotiateProtocolVersion; from it to the first ReadyForQuery, only BackendKeyData, ParameterStatus, NoticeResponse,
        // NotificationResponse (PostgreSQL 17 sends one when a login event trigger listens), an ErrorResponse and that
        // ReadyForQuery. Any other message fails the attempt as a protocol violation, in the client's own words naming its type,
        // and nothing of it is applied -- nor of anything read after it on that link: the attempt is over.
        if (_startup && _startup->outcome != startup_outcome::up) [[unlikely]] {
            if (_startup->outcome != startup_outcome::pending) {
                QB_LOG_DEBUG("[pgsql] a message read after the start-up was refused or failed: dropped");
                return;
            }
            if (!startup_admits_(msg->tag())) {
                fail_startup_on_(msg->tag());
                return;
            }
        }
        const auto it = routes_.find(msg->tag());
        if (qb::likely(it != routes_.end()))
            (this->*(it->second))(*msg);
        else
            on_unhandled_message(*msg);
        // The handler returned, so it contained that exception (on_notify, on_notice): the session goes on, and what
        // was queued behind the refusal leaves now -- nothing of the refusal is on the stack any more. This step is the
        // library's, no handler's: what a refusal reached in it throws -- the refusal marks the dispatch -- is contained
        // and logged here, and the queue goes on, the same outcome whichever callback of the chain threw first. Any
        // other exception leaves on(message), as from a handler (QB-1283).
        while (_dispatching == dispatch_state::refused) [[unlikely]] {
            _dispatching = dispatch_state::on;
            try {
                process_if_query_ready();
            } catch (std::exception const &ex) {
                if (_dispatching != dispatch_state::refused)
                    throw;
                QB_LOG_WARN("[pgsql] the error callback of a refused query threw: " << ex.what());
            } catch (...) {
                if (_dispatching != dispatch_state::refused)
                    throw;
                QB_LOG_WARN("[pgsql] the error callback of a refused query threw a non-std exception");
            }
        }
    }

    /**
     * @brief The link is gone: what was in flight on it fails, and the connection decides what follows
     *        (Huly QB-111).
     * @details A handshaking link's loss only fails the handshake's queries: the attempt that installed it
     *          decides (another attempt, or down). A ready link's loss leaves `ready` first -- a failure
     *          callback that submits again is refused, never queued on a link that is gone -- then fails
     *          the work in flight and queued, once, with `database disconnected` (error() reading it, or the
     *          FATAL that ended the session, which the query it answered failed with; Huly QB-1283); then `on_disconnected`
     *          fires with the cause, BEFORE the reconnection decision (a hook that disarms the policy
     *          prevents the run); then a run starts when the cause is not `user` and a policy is armed,
     *          else the connection is down. An error callback or the hook that calls `connect()` owns the
     *          connection from then on: this loss decides nothing after it (its link is installed once the teardown
     *          is over and the callback has returned, see `connect_awaiter`). One that calls `disconnect()` ends
     *          the matter: no run starts, whatever policy was armed when the link was lost (`down` with
     *          `down_reason::user`, at once) or is armed by that callback (the connection stays `down` as the
     *          loss left it).
     *
     * @param ev Disconnection event
     */
    void
    on(qb::io::async::event::disconnected const &ev) {
        const ended_callables::frame under{_ended};
        _link_ending = true;         // a loss the peer or the socket caused begins its teardown here
        _auth        = std::nullopt; // the link is gone: its exchange with it -- the observers read false
        this->protocol()->reset();   // the framer forgets the frame under way before any teardown hook is called
        const bool was_ready = _session_ready;
        const bool was_live  = _session_live;
        _session_ready       = false;
        _session_live        = false;
        _link_open           = false;
        _gate->live          = 0; // no session of this link may queue any more
        if (was_live)
            ++_session_ends; // the loss ends the session
        // What drop_link_() named for THIS link, never what an attempt that failed since wrote in _loss_cause: an attempt
        // made from a callback of the read dispatch fails -- its transport, its deadline -- before this teardown runs, and
        // the client's end then read as the peer's: on_disconnected(peer), and a run started after a disconnect() (QB-1283).
        _loss_cause      = _cause_set ? _drop_cause : cause_of_(ev.reason);
        _cause_set       = false;
        const auto cause = _loss_cause;
        // The backend cancel key is per-connection; drop it so a post-disconnect
        // cancel() can't address a recycled PID on the server.
        serverPid_    = 0;
        serverSecret_ = 0;
        if (auto startup = _startup)
            startup->settle(startup_outcome::failed); // the attempt that installed the link decides
        if (was_ready && cause != qb::io::down_reason::user) {
            _state = _reconnect_policy ? qb::io::connection_state::reconnecting : qb::io::connection_state::down;
            if (!_reconnect_policy)
                _down_reason = cause;
        }
        // Read before anything user code runs: a failure callback below, or the on_disconnected hook, that
        // moves the epoch -- connect(), or disconnect() on a connection this loss left reconnecting -- owns the
        // connection from then on, and this loss decides nothing after it. (A disconnect() on a connection it
        // left down: _stay_down.)
        const auto epoch = _epoch;
        // A teardown that runs after a connect() began another lifecycle writes nothing in error(), whatever ended the
        // old link -- the server's error, the loss of a live session, a link lost before its session was live --: that
        // lifecycle owns it. The server's FATAL of the old session was written over the error of a connect() that had
        // failed since.
        if (_lifecycle == _link_lifecycle) {
            restore_error_();
            if (_server_failed)
                own_error_(copy_error(_server_error));
            else if (was_live)
                own_error_(end_words::get().lost);
            else if (no_error_of_its_own_(_error))
                own_error_(cause == qb::io::down_reason::user ? error::db_error{end_words::get().by_client}
                                                              : error::db_error{end_words::get().lost});
        }
        if (was_live)
            note_session_end_(); // the session's end, recorded as said -- before any callback of the user runs (QB-1283)
        if (was_live && !_server_failed) {
            if (_completion_callback_depth != 0) {
                _deferred_disconnect = DeferredDisconnect::transport;
            } else {
                // An error callback that THROWS: the loss goes on -- the drain, the hooks, the decision --, and the
                // exception is contained here, as the drain's are. Left through here, it skipped all three: no hook,
                // no run, `reconnecting` for ever with a policy armed (QB-1283).
                try {
                    fail_current_query_(loss_of_query_in_flight_(end_words::get().lost));
                } catch (std::exception const &thrown) {
                    QB_LOG_WARN("[pgsql] the error callback of the query in flight threw at the link's loss: " << thrown.what());
                } catch (...) {
                    QB_LOG_WARN("[pgsql] the error callback of the query in flight threw at the link's loss");
                }
            }
        }
        // A link whose session the server's error ended (_server_failed: the startup's FATAL after AuthenticationOk, a
        // FATAL of a live session -- a handshake's or a ready one's --, the LISTEN replay's error): error() is that error,
        // kept apart since it was read -- an `await()` that reset error() in between loses nothing -- and the drain fails
        // the query (QB-1283). Any other live link's loss is the connection's error: on_error_query() fails the in-flight
        // query with it, or -- under a completion callback, whose return drains (its Transaction owner) -- error() reads
        // it at once. An ERROR the session went on after (a hook's query, a ready link's) ended nothing. A link lost
        // before its session was live -- closed or reset before any answer, bytes the protocol refuses, a disconnect()
        // ("by client", as after AuthenticationOk) -- reads as the loss too when the attempt holds no error of its own
        // (QB-1283); a refusal, a deadline, a startup error or what the authentication's answer threw keeps its own.
        if (_completion_callback_depth != 0) {
            // What a client's end left queued is told "by client", whatever was lost under the callback.
            if (_deferred_disconnect == DeferredDisconnect::none)
                _deferred_disconnect = cause == qb::io::down_reason::user ? DeferredDisconnect::client : DeferredDisconnect::transport;
        } else {
            // The query in flight among them, where the server's error that ended the session had not answered it: it was sent
            // after that error was read and before the link's end was. It is told its loss first, through the node that owns
            // it, and the root is current before the drain destroys that node.
            fail_all_pending_counted(end_words::get().lost);
            _replan          = replan_phase::none;
            _ready_for_query = false;
        }
        // The hook of this link's handshake: its link is gone -- lost, dropped at the deadline or by a disconnect().
        // Let go AFTER the work above was failed: a hook that waited on a query of its own session is resumed by
        // that failure first, and goes on; one that still waits elsewhere once the handshake has run again is
        // cancelled there.
        release_hook_();
        if (!was_ready)
            return;
        if (cause == qb::io::down_reason::user) {
            // disconnect() is already down: what remains is to say so, in order -- unless a connect() since
            // then started another lifecycle, which this down must not end.
            const bool current = _epoch == _user_down_epoch;
            tell_(_on_disconnected, "on_disconnected", cause);
            if (current && _epoch == _user_down_epoch)
                settle_down_(cause, _epoch);
            return;
        }
        // The state the connection is heading for -- set above, readable from the hook; the hook may still
        // change the policy, and a callback may have connected or disconnected meanwhile (the epoch says so).
        tell_(_on_disconnected, "on_disconnected", cause);
        if (epoch != _epoch)
            return; // a failure callback or the hook disconnected or connected: that call owns the state now
        if (!_reconnect_policy || _stay_down) {
            enter_down_(cause); // no policy, or a disconnect() made by a callback of this loss: it stays down
            return;
        }
        _state      = qb::io::connection_state::reconnecting;
        _recovering = true;
        try {
            auto policy = *_reconnect_policy;
            qb::io::async::coro_scheduler().spawn(run_(std::move(policy), _alive, _epoch));
        } catch (...) {
            end_run_(run_mode::recovery, _alive, _epoch);
        }
    }

    /**
     * @brief The link's teardown is over: what waited to install the next link goes on.
     * @details The last thing a standalone io's `dispose()` does, after `on(disconnected)` and the end of the
     *          transport. An attempt or an adoption that found the teardown owed or running is resumed from the
     *          scheduler's next drain -- unless a completion callback is on the stack (a disconnect() it made from
     *          outside the read dispatch ended the link in the call): its return resumes it (Huly QB-1283).
     */
    void
    on(qb::io::async::event::dispose &&) {
        _link_ending = false;
        release_link_waiters_();
    }

    /**
     * @brief Close the previous link's descriptor early and clear its per-backend state.
     *
     * Optional: every `connect()` installs its link through the same reset (fresh buffers and protocol,
     * an empty prepared-statement cache, no ParameterStatus, an idle transaction status, a re-armed
     * SCRAM gate), so a bare `connect()` after `disconnect()` needs none of it. Call it to release the
     * old descriptor before the next `connect()`. Does nothing while a connection, a handshake or a
     * reconnection run owns the link, nor while the previous link's teardown is still owed or running -- a query
     * callback that has just called `disconnect()` is inside the read dispatch of that link, and an error
     * callback of a lost link inside its teardown: the teardown releases the descriptor itself --, nor under any
     * completion callback of this connection, where no link may be installed either (Huly QB-1283): call it
     * once the callback has returned.
     *
     * @pre No pending queries on this connection (finish or drain the transaction queue first).
     */
    void
    prepare_reconnect() noexcept {
        if (_state != qb::io::connection_state::idle && _state != qb::io::connection_state::down)
            return;
        // Nor while a link is installed -- a disconnect() made outside a callback fails its work with the link still
        // open --, nor while none may be installed: under a completion callback of this connection, a drain, the
        // dispatch or the teardown of the link it would reset. The frames on the stack still read what this resets,
        // and the teardown releases the descriptor itself (Huly QB-1278, QB-1283).
        if (_link_open || !link_installable_())
            return;
        // Transport is a private base of `tcp::client`; use public `in`/`out`/`transport`.
        this->in().reset();
        this->out().reset();
        // `tcp::socket::disconnect()` is shutdown-only; the fd stays open. The next
        // `n_connect()` path requires a closed socket so `init()` opens a new fd.
        this->transport().close();
        this->reset_io_state();
        serverPid_    = 0;
        serverSecret_ = 0;
        server_params_.clear(); // server ParameterStatus is per-backend; drop the stale cache
        _settings = {};
        // P7: prepared statements are per-backend: a fresh backend does not know a cached name.
        storage_.clear();
        // No session: its end cleared the transaction status, the mark of a failed block and the block's record
        // (note_session_end_()); the next attempt starts from none all the same, as through 3.3.0 (Huly QB-1283).
        ++_block_ends;
        _txn_status      = 'I';
        _last_txn_failed = false;
        let_go_block_();
        // No link, no exchange: on(disconnected), its one owner, cleared it when the last link ended; a reset all the same.
        _auth            = std::nullopt;
        _error           = copy_error(no_error());
        _current_command = root_transaction();
        _current_query   = nullptr;
        _replan          = replan_phase::none;
        _query_sent      = false;
        _ready_for_query = false;
        _error_kept->reset(); // error() was reset above: the connection's own word
        _found_cause.reset();
        // A new attempt owes nothing of the old session: each of its statements was told its outcome when it ended. A
        // reconnection run's new link (install_link_()) is not one: the loss it follows is still owed to an await().
        _result = true;
    }

    /**
     * @brief Disconnect for good: terminal, `down` with `down_reason::user` (Huly QB-111)
     *
     * On a connection that is already `down` -- a lost link, a refused handshake, a run that gave up --, it stays
     * `down` with the reason it has.
     * Whatever the reconnection policy, an explicit disconnect starts no run, and it ends the session:
     * the listened channels are forgotten, and a later `connect()` starts a fresh session -- no LISTEN
     * replayed, no gap marker. A connection, a handshake or a run in progress is abandoned.
     *
     * Fails every in-flight and queued query, then completes the io teardown before it returns.
     * From inside a query or fluent transaction callback, queued failures run after it returns:
     * draining sooner would destroy the Transaction that owns the executing callback. Such a callback, and
     * the failure callbacks this call runs, may begin a `connect()` but not await it to its end: no link is
     * installed under them (see `connect_awaiter`).
     * Ending a ready session or a handshake, it leaves error() reading `database disconnected by client` -- from a
     * completion callback as outside one, whatever error the callback was handed or an earlier query left, and
     * whatever a failure callback of the work it drains writes after it (a query submitted again and refused, what
     * a fluent callback threw): once its teardown and its drain are over, error() reads the client's end --,
     * unless the server's error had already ended the session (a FATAL read, a LISTEN replay it failed): that
     * error stays, the server having ended the session first. With no session to end -- the connection idle or
     * already `down` -- error() keeps what it holds; between two attempts it ends the run, error() reading the last
     * attempt's error whatever a statement refused meanwhile wrote; ending an attempt whose transport is still
     * being made (TCP, the SSLRequest, the TLS handshake), which holds no error of its own yet -- error() reading
     * nothing, or the error an earlier `connect()` left --, it reads `database disconnected by client` too (Huly
     * QB-1283).
     * Outside message dispatch, `on(disconnected)` has run and the watcher is stopped. It runs no loop pass, so no other
     * watcher and no coroutine is resumed under the caller -- safe from a coroutine body; the
     * coroutines awaiting a failed query resume at the caller's next pass (Huly QB-253). From
     * inside one of this client's own protocol handlers the teardown runs right after that
     * dispatch returns, in the same pass -- qb-io's `disconnect_now()`, as qbm-redis uses it.
     *
     * Nothing a callback throws leaves `disconnect()` (Huly QB-1284): what the error callback of the query in flight
     * throws is contained and logged, as what a callback of the queued work throws is, and as both are at a link's
     * loss -- every step goes on as if the callback had returned. Through 3.3.0 the exception of the query in flight
     * left `disconnect()`, the session half ended. Nor does the memory refused to the text of that query's outcome:
     * the drain tells it. The function is not `noexcept`: it promises nothing for an allocation it is refused itself.
     */
    void
    disconnect() {
        const ended_callables::call under{_ended};
        disconnect_();
    }

private:
    void
    disconnect_() {
        switch (_state) {
            case qb::io::connection_state::idle:
                return;
            case qb::io::connection_state::down:
                // Already down, and it stays so. Said from an error callback or the hook of a loss that is still
                // deciding -- no policy was armed when the link was lost --, this is what keeps a policy that
                // callback arms from starting a run: an explicit disconnect starts none, whatever the policy.
                // And the session ends, as from every other state: the listened set is forgotten.
                _stay_down = true;
                end_session_();
                return;
            case qb::io::connection_state::ready: {
                // Leave `ready` before teardown so a new query is refused immediately.
                _state           = qb::io::connection_state::down;
                _down_reason     = qb::io::down_reason::user;
                _user_down_epoch = ++_epoch;
                name_cause_(qb::io::down_reason::user); // before end_session_() runs anything of the user
                end_session_();
                // The teardown, in the call (drop_link_ -> disconnect_now()): on(disconnected) says so and
                // settles down. It used to be a deferred disconnect() followed by a nested listener pass,
                // which re-entered the coroutine scheduler from a coroutine body (Huly QB-253).
                drop_link_(qb::io::down_reason::user);
                // A link lost under a failure callback of end_session_() left nothing to drop, and no teardown follows
                // here: what waited to install a link under that callback is let go by this call.
                release_link_waiters_();
                return;
            }
            default: {
                ++_epoch; // the attempt or the run in progress steps aside at its next step
                // For a run that waits between two attempts, or an attempt whose transport is being made, that step is
                // the scheduler's next drain -- not the back-off's end, not the connector's report.
                release_waits_();
                _adopted.reset(); // an adoption superseded before its coroutine ran: its transport closes here
                name_cause_(qb::io::down_reason::user);
                end_session_();
                drop_link_(qb::io::down_reason::user);
                // Neither a session nor a link to end -- the transport still being made: an attempt that holds no error of
                // its own ends by the client, error() reading nothing yet or what an earlier lifecycle left there
                // (`_error_stale`); a run between two attempts keeps its last attempt's (QB-1283). Read on the
                // connection's own word: this is where disconnect() reads error() to decide.
                restore_error_();
                if (_error_stale || no_error_of_its_own_(_error))
                    own_error_(end_words::get().by_client);
                enter_down_(qb::io::down_reason::user);
                return;
            }
        }
    }

private:
    /**
     * @brief An explicit disconnect ends the session: what was queued fails now, with the client's
     *        reason, and the session's state -- the listened set, the gap a next connection would follow
     *        -- is forgotten.
     * @details Keep the active callback's Transaction owner queued until it returns; its scope guard
     *          drains pending work at that point. Outside a callback, fail synchronously. Either way error()
     *          reads `database disconnected by client` -- said here BEFORE anything of the user runs
     *          (`say_client_end_()`), never left to the query's error a callback was handed or an earlier
     *          query's; what a failure callback pushes or throws after it is put back at the drain and before a
     *          hook, and what its connect() makes the connection say stands --, unless the server's error ended
     *          the session first (`_server_failed`): the connection's word is that one (Huly QB-1283).
     *          Nothing a callback throws leaves it: an end that has begun throws nothing of the user's (Huly QB-1284).
     */
    void
    end_session_() {
        _listened.clear();
        _ever_ready = false;
        if (!_session_live)
            return;
        _session_live = false;
        ++_session_ends; // the client's end ends the session
        // And its exchange, before any callback of the application runs: the connection is down from here, its link only
        // about to be dropped, and nothing of it may read authenticated or bound (Huly QB-1286). on(disconnected) ends
        // the exchange of a link the peer or the socket ends.
        _auth = std::nullopt;
        say_client_end_();
        note_session_end_(); // the session's end, recorded as said -- before any callback of the user runs (QB-1283)
        if (_completion_callback_depth != 0) {
            _deferred_disconnect = DeferredDisconnect::client;
        } else {
            // The query in flight first, then the drain (fail_all_pending_counted()): the queued work -- and the query in
            // flight once more where this first telling could not be made, the text of its outcome refused its memory. An
            // error callback that THROWS is contained and logged, as at a link's loss, and the session's end goes on as if
            // it had returned -- the drain, the last word, and in disconnect() the drop: left through here, it skipped all
            // three, the link stayed installed and the next session sent this one's queue (QB-1283). Nothing of it leaves
            // disconnect() either, nor does that refusal (QB-1284).
            // The drain destroys the Transaction of the query just failed while the link is still open: the root is current
            // before it, and that query's answer, read under a drained callback that runs the loop, finds no command
            // (QB-1283).
            if (_current_query != nullptr)
                fail_query_in_flight_contained_(end_words::get().by_client);
            fail_all_pending_counted(end_words::get().by_client);
        }
    }
};

/**
 * @brief CRTP base for LISTEN/NOTIFY consumers (mirrors `RedisConsumer` + derived).
 *
 * `Derived` implements `deliver_pg_notify(::qb::pg::notification &&)` and inherits this class as
 * `notify_consumer<QB_IO_, Derived>` (see `notify_cb_consumer`, `notify_co_consumer`). The connection
 * calls three more hooks, defaulted here, that a consumer hides when it needs them (Huly QB-111):
 * `on_pg_notify_gap(gap_info)` when a session that follows an earlier ready one becomes ready, before any
 * notification of that session; `on_pg_notify_down()` when the connection settles `down` (as `on_down`);
 * `on_pg_notify_lifecycle_start()` when a `connect()` leaves `idle` or `down`. None of them may destroy the
 * connection, nor may a consumer's `on_notify`, `on_gap` or `on_notify_dropped`: qb-io's dispatch, or the connection
 * itself, reads the object after them (see `Database::on_connected()`: defer the destruction past the callback).
 */
template <typename QB_IO_, typename Derived>
class notify_consumer : public Database<QB_IO_, Derived> {
public:
    notify_consumer()
        : Database<QB_IO_, Derived>() {}

    explicit notify_consumer(std::string const &connection_opts)
        : Database<QB_IO_, Derived>(connection_opts) {}

    void
    consume_pg_notify(::qb::pg::notification &&n) {
        static_cast<Derived *>(this)->deliver_pg_notify(std::move(n));
    }

    void
    on_pg_notify_gap(::qb::io::gap_info) {}
    void
    on_pg_notify_down() {}
    void
    on_pg_notify_lifecycle_start() {}
};

/**
 * @brief LISTEN/NOTIFY consumer that delivers to callbacks only (Huly QB-1092; see `redis::tcp::cb_consumer`).
 *
 * Every NOTIFY goes to `on_notify`, on the connection's thread, as it is read; nothing is queued, so
 * nothing is ever dropped -- until 3.3 this name was an alias of `notify_co_consumer`, whose queue a
 * callback-only program never read: it filled, and every later NOTIFY was counted and logged as dropped.
 * A hole in the stream is reported to `on_gap` (Huly QB-111): after a reconnection the server's
 * NOTIFYs of the gap are lost, so `on_gap({qb::io::gap_reason::reconnect, 0})` is called when the new
 * session is ready, before its first `on_notify` and before `on_connected` -- the moment to resynchronise
 * from the source of truth, on this very connection if need be: it accepts queries already. An exception
 * escaping either callback is contained and logged; neither may destroy the connection (`notify_consumer`). Normal
 * queries run on the same connection.
 */
template <typename QB_IO_>
class notify_cb_consumer : public notify_consumer<QB_IO_, notify_cb_consumer<QB_IO_>> {
    using base_type = notify_consumer<QB_IO_, notify_cb_consumer<QB_IO_>>;

    hook_of<std::function<void(::qb::pg::notification &&)>> on_notify_{};
    hook_of<std::function<void(::qb::io::gap_info)>>        on_gap_{};

    /// `hook` by value: it may be replaced while it runs.
    template <typename Hook, typename Arg>
    static void
    call_(hook_of<Hook> const hook, Arg &&arg, char const *what) noexcept {
        try {
            hook->value(std::forward<Arg>(arg));
        } catch (std::exception const &ex) {
            QB_LOG_WARN("[pgsql] notify_cb_consumer " << what << " callback error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[pgsql] notify_cb_consumer " << what << " callback threw a non-std exception");
        }
    }

public:
    notify_cb_consumer()
        : base_type() {}

    explicit notify_cb_consumer(std::string const &opts)
        : base_type(opts) {}

    /** @brief The callback each NOTIFY is delivered to (replaces any previous one). */
    notify_cb_consumer<QB_IO_> &
    on_notify(std::function<void(::qb::pg::notification &&)> cb) {
        this->set_hook_(on_notify_, std::move(cb));
        return *this;
    }

    /** @brief The callback told of each hole in the stream, before the next `on_notify` (Huly QB-111). */
    notify_cb_consumer<QB_IO_> &
    on_gap(std::function<void(::qb::io::gap_info)> cb) {
        this->set_hook_(on_gap_, std::move(cb));
        return *this;
    }

    void
    deliver_pg_notify(::qb::pg::notification &&n) {
        if (on_notify_) {
            call_(on_notify_, std::move(n), "on_notify");
            return;
        }
        QB_LOG_INFO("[pgsql] NOTIFY pid=" << n.server_backend_pid << " channel=" << n.channel << " payload=" << n.payload);
    }

    void
    on_pg_notify_gap(::qb::io::gap_info info) {
        this->count_gap();
        if (on_gap_) {
            call_(on_gap_, info, "on_gap");
            return;
        }
        QB_LOG_INFO("[pgsql] notify_cb_consumer: notifications were lost here (" << ::qb::io::gap_reason_name(info.reason)
                                                                                 << "); set on_gap to resynchronise");
    }
};

/**
 * @brief LISTEN/NOTIFY consumer with `co_await receive()` (see `redis::tcp::co_consumer`): a bounded
 *        stream of notifications and gap markers, plus an optional `on_notify` callback.
 *
 * The stream holds up to `notify_channel_capacity()` elements (8192 by default). It ends only when the
 * connection reaches `down` (Huly QB-111): `receive()` then yields what it holds and `std::nullopt` --
 * `down_reason()` says why. A loss the reconnection run recovers does not end it: the run replays the
 * listened channels and the stream says where it has a hole, with a gap marker
 * (`notification::kind == notification_kind::gap`) placed before the first notification of the new
 * session (`gap.reason == qb::io::gap_reason::reconnect`). A full stream is a hole too: the NOTIFY
 * that does not fit is counted in `stats().notifications_dropped`, handed to `on_notify_dropped` (or
 * logged), and a marker with `gap.reason == overflow` and `gap.lost` -- every drop up to the next
 * delivered notification, coalesced -- precedes the next notification the stream takes, or ends what the
 * reader drained. Markers are always on. A later `connect()` after `down` serves a new stream, starting
 * with what the old one held and was not read.
 */
template <typename QB_IO_>
class notify_co_consumer : public notify_consumer<QB_IO_, notify_co_consumer<QB_IO_>> {
    using base_type           = notify_consumer<QB_IO_, notify_co_consumer<QB_IO_>>;
    using notify_channel_type = qb::io::async::channel<::qb::pg::notification>;

    static constexpr std::size_t default_notify_channel_capacity = 8192;
    /// Room beyond the capacity: a marker queued with the notification after it, and the last marker of a
    /// stream that ends full -- so a marker never needs a place a notification took.
    static constexpr std::size_t marker_room = 2;

    std::size_t                          notify_capacity_ = default_notify_channel_capacity;
    std::unique_ptr<notify_channel_type> notify_channel_ = std::make_unique<notify_channel_type>(default_notify_channel_capacity + marker_room);
    hook_of<std::function<void(::qb::pg::notification &&)>> on_notify_dropped_{};
    hook_of<std::function<void(::qb::pg::notification &&)>> on_notify_callback_{};
    std::optional<::qb::io::gap_info>                       pending_gap_{};    ///< losses no marker in the stream carries yet
    std::deque<::qb::io::gap_info>                          marker_infos_{};   ///< what each marker in the stream says, oldest first
    bool                                                    marker_is_tail_{}; ///< the last element queued is a marker not yet read

    /// Merge a loss into `into`: a reconnection among them makes the reason; drops add up.
    static void
    merge_(::qb::io::gap_info &into, ::qb::io::gap_info const &loss) noexcept {
        if (loss.reason == ::qb::io::gap_reason::reconnect)
            into.reason = ::qb::io::gap_reason::reconnect;
        into.lost += loss.lost;
    }

    /// A loss at the current end of the stream: into the marker that already ends it, else pending.
    void
    note_loss_(::qb::io::gap_info const &loss) {
        if (marker_is_tail_) {
            merge_(marker_infos_.back(), loss);
            return;
        }
        if (pending_gap_)
            merge_(*pending_gap_, loss);
        else
            pending_gap_ = loss;
    }

    /// Queue the pending loss as a marker; the caller made sure there is room for it. Refused its memory, it stays pending.
    void
    queue_marker_() noexcept {
        try {
            marker_infos_.push_back(*pending_gap_); // first: a marker in the stream has its account
            auto                   unsent = qb::scope_guard([this] { marker_infos_.pop_back(); });
            ::qb::pg::notification marker;
            marker.kind = ::qb::pg::notification_kind::gap;
            if (!notify_channel_->try_send(std::move(marker)))
                return; // closed: the stream already ended
            unsent.dismiss();
        } catch (std::bad_alloc const &) {
            return;
        }
        pending_gap_.reset();
        marker_is_tail_ = true;
        this->count_gap();
    }

    /// Queue one NOTIFY, the hole before it first. False when the stream has no room for it, or no memory.
    [[nodiscard]] bool
    queue_(::qb::pg::notification &n) noexcept {
        if (notify_channel_->size() >= notify_capacity_)
            return false;
        if (pending_gap_) {
            queue_marker_();
            if (pending_gap_)
                return false;
        }
        try {
            return notify_channel_->try_send(std::move(n)); // which moves it only into a place it has
        } catch (std::bad_alloc const &) {
            return false;
        }
    }

public:
    notify_co_consumer()
        : base_type() {}

    explicit notify_co_consumer(std::string const &opts, std::size_t notify_capacity = default_notify_channel_capacity)
        : base_type(opts)
        , notify_capacity_(notify_capacity)
        , notify_channel_(std::make_unique<notify_channel_type>(notify_capacity + marker_room)) {}

    /**
     * @brief Optional callback invoked for each NOTIFY before it is queued for `receive()` (markers are
     *        not passed to it).
     */
    notify_co_consumer<QB_IO_> &
    on_notify(std::function<void(::qb::pg::notification &&)> cb) {
        this->set_hook_(on_notify_callback_, std::move(cb));
        return *this;
    }

    void
    deliver_pg_notify(::qb::pg::notification &&n) {
        if (const auto told = on_notify_callback_) { // held: it may be replaced while it runs
            try {
                told->value(::qb::pg::notification{n});
            } catch (std::exception const &ex) {
                QB_LOG_WARN("[pgsql] notify_co_consumer on_notify callback error: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[pgsql] notify_co_consumer on_notify callback threw a non-std exception");
            }
        }
        if (queue_(n)) {
            marker_is_tail_ = false;
            return;
        }
        this->count_notification_dropped();
        note_loss_(::qb::io::gap_info{::qb::io::gap_reason::overflow, 1});
        if (const auto told = on_notify_dropped_) {
            try {
                told->value(std::move(n));
            } catch (std::exception const &ex) {
                QB_LOG_WARN("[pgsql] notify_co_consumer on_notify_dropped error: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[pgsql] notify_co_consumer on_notify_dropped threw a non-std exception");
            }
        } else {
            QB_LOG_WARN("[pgsql] notify_co_consumer: notification dropped (buffer full, or no memory for it)");
        }
    }

    /// A reconnected session is ready (Huly QB-111): the hole's marker is queued now, unless the stream is full,
    /// ahead of the notifications that session received while it was handshaking.
    void
    on_pg_notify_gap(::qb::io::gap_info info) {
        note_loss_(info);
        if (pending_gap_ && notify_channel_->size() < notify_capacity_ + 1)
            queue_marker_();
    }

    /// The connection is down: the stream ends -- its last hole said first -- and drains, then nullopt.
    void
    on_pg_notify_down() {
        if (pending_gap_)
            queue_marker_(); // marker_room keeps a place for it
        notify_channel_->close();
    }

    /**
     * @brief A connect() leaves `down`: a new stream, carrying over, in order, what the old one held and
     *        was not read (Huly QB-252: a closed channel never reopens).
     */
    void
    on_pg_notify_lifecycle_start() {
        if (!notify_channel_->is_closed())
            return;
        auto fresh = std::make_unique<notify_channel_type>(notify_capacity_ + marker_room);
        // Its places first: what is moved below asks for nothing, and a refusal here leaves the old stream whole.
        for (std::size_t places = notify_channel_->size(); places != 0; --places)
            (void) fresh->try_send({});
        while (fresh->try_recv())
            ;
        while (auto unread = notify_channel_->try_recv())
            (void) fresh->try_send(std::move(*unread)); // never full: same capacity, at most as many
        notify_channel_ = std::move(fresh);
    }

    notify_co_consumer<QB_IO_> &
    on_notify_dropped(std::function<void(::qb::pg::notification &&)> cb) {
        this->set_hook_(on_notify_dropped_, std::move(cb));
        return *this;
    }

    /** @brief How many elements the stream holds before a NOTIFY is dropped (markers have their own room). */
    [[nodiscard]] std::size_t
    notify_channel_capacity() const noexcept {
        return notify_capacity_;
    }

    /**
     * @brief Await the next element of the stream: a NOTIFY or a gap marker (`kind`); `std::nullopt`
     *        once the connection is down and what the stream held is read (Huly QB-111).
     *
     * A hole the reader caught up with -- drops after the last notification queued -- is queued as a
     * marker here, so a reader that drained the stream still learns of it.
     *
     * A direct coroutine member, NOT an immediately-invoked lambda `[this]{...}()`, whose closure would die at the end of
     * this call under the frame (a dangling-closure UAF, ASan-blind). Resumed after the consumer's destruction -- a value
     * handed to it before --, it reads nothing of the consumer: its liveness, held by value, is read first, and a gap
     * then comes without its account (Huly QB-1283).
     */
    [[nodiscard]] qb::io::async::task<std::optional<::qb::pg::notification>>
    receive() {
        if (pending_gap_ && notify_channel_->size() == 0 && !notify_channel_->is_closed())
            queue_marker_();
        const auto alive = this->connection_liveness_(liveness_key{});
        auto       next  = co_await notify_channel_->recv();
        if (next && alive.alive() && next->kind == ::qb::pg::notification_kind::gap && !marker_infos_.empty()) {
            next->gap = marker_infos_.front();
            marker_infos_.pop_front();
            if (marker_infos_.empty())
                marker_is_tail_ = false;
        }
        if (!next && alive.alive() && pending_gap_) [[unlikely]] { // the hole the stream ended on, whose marker had no memory
            next.emplace();
            next->kind = ::qb::pg::notification_kind::gap;
            next->gap  = *std::exchange(pending_gap_, std::nullopt);
            this->count_gap();
        }
        co_return next;
    }

    ~notify_co_consumer() {
        notify_channel_->close();
    }
};

} // namespace detail

/**
 * @brief Type alias for database with custom I/O handler
 *
 * Provides a convenient alias for creating database clients with
 * different I/O handlers. This allows for flexibility in choosing
 * the networking implementation while maintaining a consistent API.
 *
 * @tparam QB_IO_ I/O handler type that provides networking capabilities
 */
template <typename QB_IO_>
using database = detail::Database<QB_IO_, void>;

/**
 * @brief The handshake hook's write handle (`database::set_handshake`, Huly QB-111).
 */
using handshake_session = detail::handshake_session;

/**
 * @brief Type alias for transaction base class
 *
 * Provides a convenient alias for the transaction base class.
 * Use this type to work with database transactions including
 * begin, commit, rollback, and savepoint operations.
 */
using transaction = detail::Transaction;

/**
 * @brief Type alias for query result set
 *
 * Provides a convenient alias for working with query results.
 * The result set contains the rows and columns returned by a query.
 */
using results = detail::resultset;

/**
 * @brief Type alias for query parameters
 *
 * Provides a convenient alias for binding parameters to prepared statements.
 * Parameters can be bound by position or name, depending on the query style.
 */
using params = detail::QueryParams;

/**
 * @brief No-op success handler for callback-style `execute` / `prepare` when chaining with
 * `.await()`.
 */
struct discard_query_results_t {
    void
    operator()(detail::Transaction &, results) const noexcept {}
};

struct discard_error_t {
    void
    operator()(error::db_error const &) const noexcept {}
};

struct discard_prepare_t {
    void
    operator()(detail::Transaction &, detail::PreparedQuery const &) const noexcept {}
};

inline constexpr discard_query_results_t discard_query{};
inline constexpr discard_error_t         discard_error{};
inline constexpr discard_prepare_t       discard_prepare{};

/**
 * @brief Coroutine awaiter for `Reply<T>` (no-callback overloads of `execute`, `prepare`, …).
 */
template <typename T>
using pg_reply_awaiter = detail::pg_reply_awaiter<T>;

/**
 * @brief TCP transport namespace
 *
 * Contains database clients that use TCP transport for PostgreSQL communication.
 */
struct tcp {
    /**
     * @brief Database client with plain TCP transport
     *
     * Database client implementation using unencrypted TCP connections.
     * Suitable for local networks or when using an external encryption layer.
     */
    using database = detail::Database<qb::io::transport::tcp, void>;

    /**
     * @brief LISTEN/NOTIFY consumer with callback-only delivery: nothing queued, nothing dropped (see
     *        `redis::tcp::cb_consumer`).
     */
    using notify_cb_consumer = detail::notify_cb_consumer<qb::io::transport::tcp>;

    /**
     * @brief LISTEN/NOTIFY consumer with `co_await receive()` (see `redis::tcp::co_consumer`).
     */
    using notify_co_consumer = detail::notify_co_consumer<qb::io::transport::tcp>;
#ifdef QB_HAS_SSL
    /**
     * @brief SSL transport namespace
     *
     * Contains database clients that use SSL/TLS encrypted transport
     * for secure communication with PostgreSQL servers.
     */
    struct ssl {
        /**
         * @brief Database client with SSL transport
         *
         * Database client implementation using SSL/TLS encrypted connections.
         * Recommended for production environments and connections over
         * public networks for enhanced security.
         */
        using database = detail::Database<qb::io::transport::stcp, void>;

        using notify_cb_consumer = detail::notify_cb_consumer<qb::io::transport::stcp>;
        using notify_co_consumer = detail::notify_co_consumer<qb::io::transport::stcp>;
    };
#endif
};

} // namespace qb::pg

namespace qb::pg::detail {
/// The connection's liveness for a notify consumer's receive(), which copies it into its frame: read on the connection
/// itself, never through Transaction::liveness_()'s virtual call (Huly QB-1283).
template <typename QB_IO_, typename NotifyDerived>
liveness const &
Database<QB_IO_, NotifyDerived>::connection_liveness_(liveness_key) const noexcept {
    return _alive;
}

/// Whether the thread's loop runs code now: a watcher or a timer (libev's depth), a deferred call -- drained inside the loop
/// or at the tail of a run, after libev's run returned (`listener::is_draining_deferred()`) --, a coroutine its scheduler
/// drains or resumes inline (Huly QB-1283).
[[nodiscard]] inline bool
loop_runs() noexcept {
    auto const &thread = qb::io::async::detail::thread_loop();
    return thread.resuming_inline() || (thread.scheduler != nullptr && thread.scheduler->is_draining_ready())
           || (thread.raw != nullptr && ev_depth(thread.raw) != 0) || qb::io::async::listener::current.is_draining_deferred();
}

/// The failure's mark is the loop's count of events at that moment, + 1: an event it counts since -- a watcher, a timer, a
/// coroutine, a deferred call drained at the tail of a run -- means the loop ran between that call and an await(). And the
/// run a core was in: between two event handlers or tick callbacks of a pass, two events it replays, the loop counts
/// nothing (`current_run()`; one and the same off a core) (QB-1283).
template <typename QB_IO_, typename NotifyDerived>
void
Database<QB_IO_, NotifyDerived>::hook_keep_found_cause(error::db_error const &why, hook_key) noexcept {
    if (!_found_cause && (why.sqlstate != sqlstate::unknown_code || std::string_view{why.what()} != std::string_view{no_error_yet}))
        _found_cause = copy_error(why);
    if (_dispatching == dispatch_state::off && (_drain_depth | _hooks_told) == 0 && _await_frames == nullptr
        && _state == qb::io::connection_state::ready && !loop_runs()) [[unlikely]] {
        _failed_in_call = qb::io::async::listener::current.total_events_processed() + 1;
        _failed_in_run  = qb::io::async::detail::current_run();
    }
}

/// That failure, for the await() chained on its call: neither another call (on_new_command()) nor the loop ran since, and
/// the program is still in the run that made it.
template <typename QB_IO_, typename NotifyDerived>
bool
Database<QB_IO_, NotifyDerived>::hook_failed_in_call(hook_key) const noexcept {
    return _failed_in_call != 0 && _failed_in_call == qb::io::async::listener::current.total_events_processed() + 1
           && _failed_in_run == qb::io::async::detail::current_run();
}

template <typename QB_IO_, typename NotifyDerived>
void
Database<QB_IO_, NotifyDerived>::on_new_command() {
    if (_failed_in_call != 0 && (_completion_callback_depth | _drain_depth) == 0 && _dispatching == dispatch_state::off) [[unlikely]]
        _failed_in_call = 0; // another call: what failed before it is an earlier operation's, told to its own caller
    if (!_ready_for_query || !_session_live)
        return;                          // it waits for its turn: nothing leaves, nothing ends
    ended_callables::call under{_ended}; // its end is the call's last step: a callback may have owned the connection
    try {
        process_if_query_ready();
    } catch (...) {
        under.leave(); // the push takes its command back, then ends what waits
        throw;
    }
}

template <typename QB_IO_, typename NotifyDerived>
QB_NOINLINE QB_COLD bool
Database<QB_IO_, NotifyDerived>::hook_go_on(hook_key) noexcept {
    if (!_session_live || _ready_for_query || _query_sent)
        return false; // a callback threw, and the queue went on
    _current_command       = root_transaction();
    _current_query         = nullptr;
    _active_copy_operation = nullptr;
    if (_dispatching == dispatch_state::off)
        go_on_();
    else {
        _ready_for_query = true;
        _dispatching     = dispatch_state::refused;
    }
    return true;
}

template <typename QB_IO_, typename NotifyDerived>
void
Database<QB_IO_, NotifyDerived>::go_on_() noexcept {
    while (_session_live) {
        try {
            if (!process_query(nullptr) && _session_live)
                _ready_for_query = true;
            return;
        } catch (...) {
            if (!_session_live || _ready_for_query || _query_sent)
                return; // a callback's, contained: the queue went on
        }
        _active_copy_operation = nullptr;
        _current_command       = next_transaction(root_transaction());
        _current_query         = _current_command->next_query();
        if (_current_query == nullptr) {
            _ready_for_query = true;
            return;
        }
        try {
            on_error_query(refused_memory());
        } catch (...) {
        }
    }
}

/// One reading of the string in flight for both answers (Huly QB-1283). A unit's or a stream's block is watched, from its
/// BEGIN on: its record is that watch, and what such a BEGIN, in flight, leaves open is the plain block it was sent in, if
/// one was. The node of the query is read only while that query is in flight, which it owns: a session ended by a callback
/// of a node leaving the queue has no current node to read. A string answered early
/// was told its answer, which says nothing of an end it carried: the unit or the stream that still holds its block says it,
/// else what the next session's COMMIT is told does.
template <typename QB_IO_, typename NotifyDerived>
ends_found
Database<QB_IO_, NotifyDerived>::ends_at_session_end_() const {
    if (_current_query != nullptr && _query_sent) {
        const auto before = sent_in_();
        if (before == block_before::watched || _current_command == nullptr || !_current_command->turn_check_())
            return ends_of_query_in_flight_(before);
        return {ends_of_query_in_flight_(block_before::watched).in_flight, before == block_before::none ? plain_end::none : plain_end::lost};
    }
    if (_ends_answered) [[unlikely]]
        return {_ends_answered->in_flight, _block ? _ends_answered->open : told_to_units_(*_ends_answered)};
    if (_block)
        return {noted_doubt_of(_block->noted), plain_end::none};
    return {
        plain_end::none, _txn_status == 'I'              ? plain_end::none
                         : _owed == owed_word::committed ? plain_end::commit_in_doubt
                         : _owed == owed_word::prepared  ? plain_end::prepare_in_doubt
                                                         : plain_end::lost
    };
}

/// The query in flight told its outcome at the session's end, its error callback's exception contained as the drain's are:
/// the drain, and what follows it, goes on (Huly QB-1283).
template <typename QB_IO_, typename NotifyDerived>
void
Database<QB_IO_, NotifyDerived>::fail_query_in_flight_contained_(error::db_error const &err) noexcept {
    try {
        fail_current_query_(loss_of_query_in_flight_(err));
    } catch (std::exception const &thrown) {
        QB_LOG_WARN("[pgsql] the error callback of the query in flight threw at the session's end: " << thrown.what());
    } catch (...) {
        QB_LOG_WARN("[pgsql] the error callback of the query in flight threw at the session's end");
    }
}

} // namespace qb::pg::detail

#include "./with_transaction.h"

namespace qb::allocator {

/**
 * @brief Specialization for pipe allocation with PostgreSQL messages
 *
 * Allows PostgreSQL messages to be allocated with the pipe allocator.
 * This specialization enables efficient memory management for message processing.
 *
 * @param message PostgreSQL message to allocate
 * @return pipe<char>& Reference to the pipe containing the allocated message
 */
template <>
pipe<char> &pipe<char>::put<qb::pg::detail::message>(const qb::pg::detail::message &);

} // namespace qb::allocator
