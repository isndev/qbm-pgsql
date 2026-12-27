/**
 * @file protocol.h
 * @brief PostgreSQL wire protocol implementation
 *
 * This file implements the PostgreSQL wire protocol (version 3.0) used for
 * client-server communication. It defines message formats, tags, and data
 * structures used in the protocol.
 *
 * The implementation includes:
 * - Message tag definitions for all protocol messages
 * - Authentication method constants
 * - Message parsing and construction utilities
 * - Row and field data handling
 *
 * @see https://www.postgresql.org/docs/current/protocol.html
 * @see https://www.postgresql.org/docs/current/protocol-message-formats.html
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#pragma once

#include <cstddef>
#include <functional>
#include <iosfwd>
#include <iterator>
#include <limits>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "common.h"
#include "error.h"

namespace qb {
namespace protocol {
template <typename IO_>
class pgsql;
} // namespace protocol
namespace pg {
namespace detail {

/**
 * @brief PostgreSQL message tags
 *
 * These single-byte codes identify message types in the PostgreSQL protocol.
 * Each message begins with a tag byte followed by message length and payload.
 *
 * Tags are marked as:
 * - (F) Frontend (client to server)
 * - (B) Backend (server to client)
 * - (B&F) Both directions
 *
 * @note Same byte, different directions: PostgreSQL reuses type bytes for F vs B
 *       (e.g. `'C'` = Close from client, CommandComplete from server; `'D'` = Describe
 *       vs DataRow; `'E'` = Execute vs ErrorResponse; `'H'` = Flush vs CopyOutResponse).
 *       Routing uses direction: `message::frontend_tags()` vs `backend_tags()`, and
 *       incoming handlers only interpret **backend** meanings.
 *
 * @see https://www.postgresql.org/docs/current/protocol-message-formats.html
 */
// Keep the four-byte representation on supported targets while accepting every wire byte, including
// tags the protocol has not assigned. A fixed underlying type gives those values
// defined enum semantics without adding a member to exhaustive client switches.
enum message_tag : int {
    empty_tag                 = '\0', /** (F) Startup message, SSL request, cancel request */
    authentication_tag        = 'R',  /**< (B) All authentication requests begin with 'R' */
    backend_key_data_tag      = 'K',  /**< (B) Backend key data (cancellation key data) */
    bind_tag                  = 'B',  /**< (F) Bind parameters command */
    bind_complete_tag         = '2',  /**< (B) Server's reply to bind complete command */
    close_tag                 = 'C',  /**< (F) Close prepared statement or a portal */
    close_complete_tag        = '3',  /**< (B) Server's acknowledgment of close command */
    command_complete_tag      = 'C',  /**< (B) Command completed normally */
    copy_data_tag             = 'd',  /**< (B&F) Data for COPY operation */
    copy_done_tag             = 'c',  /**< (B&F) COPY data transfer completed */
    copy_fail_tag             = 'f',  /**< (F) COPY failed */
    copy_in_response_tag      = 'G',  /**< (B) Server ready for COPY from client */
    copy_out_response_tag     = 'H',  /**< (B) Server ready for COPY to client */
    copy_both_response_tag    = 'W',  /**< (B) Server ready for bidirectional COPY */
    data_row_tag              = 'D',  /**< (B) Data row in a query result */
    describe_tag              = 'D',  /**< (F) Request detail about a prepared statement or portal */
    empty_query_response_tag  = 'I',  /**< (B) Response to an empty query string */
    error_response_tag        = 'E',  /**< (B) Error report */
    execute_tag               = 'E',  /**< (F) Execute a prepared statement */
    flush_tag                 = 'H',  /**< (F) Force server to deliver pending output */
    function_call_tag         = 'F',  /**< (F) Function call request */
    function_call_resp_tag    = 'V',  /**< (B) Function call result */
    no_data_tag               = 'n',  /**< (B) No data to return */
    notice_response_tag       = 'N',  /**< (B) Notice report */
    notification_resp_tag     = 'A',  /**< (B) Asynchronous notification */
    parameter_description_tag = 't',  /**< (B) Statement parameter description */
    parameter_status_tag      = 'S',  /**< (B) Server parameter status report */
    parse_tag                 = 'P',  /**< (F) Parse a prepared statement */
    parse_complete_tag        = '1',  /**< (B) Parse complete */
    password_message_tag      = 'p',  /**< (F) Password response */
    portal_suspended_tag      = 's',  /**< (B) Portal execution suspended (partial result) */
    query_tag                 = 'Q',  /**< (F) Simple query */
    ready_for_query_tag       = 'Z',  /**< (B) Server is ready for a new query */
    row_description_tag       = 'T',  /**< (B) Row description for query results */
    sync_tag                  = 'S',  /**< (F) Synchronize command sequence */
    terminate_tag             = 'X',  /**< (F) Terminate session */
};
typedef std::set<message_tag> tag_set_type;

/**
 * @brief Authentication methods used by PostgreSQL
 *
 * These values are used in authentication request messages to indicate
 * what type of authentication the server requires from the client.
 *
 * @see https://www.postgresql.org/docs/current/protocol-flow.html#PROTOCOL-FLOW-AUTH
 */
enum auth_states {
    OK         = 0, /**< Specifies that the authentication was successful. */
    KerberosV5 = 2, /**< Specifies that Kerberos V5 authentication is required. */
    Cleartext  = 3, /**< Specifies that a clear-text password is required. */
    /**
     * Specifies that an MD5-encrypted password is required.
     * Message contains additional 4 bytes of salt
     */
    MD5Password   = 5,
    SCMCredential = 6, /**< Specifies that an SCM credentials message is required. */
    GSS           = 7, /**< Specifies that GSSAPI authentication is required. */
    /**
     * Specifies that this message contains GSSAPI or SSPI data.
     * Message contains additional bytes with GSSAPI or SSPI authentication data.
     */
    GSSContinue               = 8,
    SSPI                      = 9,  /**< Specifies that SSPI authentication is required. */
    SCRAM_SHA256              = 10, /**< Specifies that SCRAM-SHA-256 authentication is required. */
    SCRAM_SHA256_CLIENT_PROOF = 11, /**< Message contains SCRAM-SHA-256 client proof. */
    SCRAM_SHA256_SERVER_CHECK = 12  /**< Message contains SCRAM-SHA-256 server signature. */
};

struct row_data;
struct notice_message;

/**
 * @brief On-the-wire message of PostgreSQL protocol v3
 *
 * This class represents a message in the PostgreSQL wire protocol,
 * providing methods to read from and write to the message buffer.
 * It handles all the message encoding/decoding according to the protocol.
 *
 * @see https://www.postgresql.org/docs/current/protocol-message-formats.html
 */
class message {
public:
    /** Buffer type for the message */
    typedef std::vector<char> buffer_type;

    /** Input iterator for the message buffer */
    typedef buffer_type::const_iterator const_iterator;
    /** Output iterator for the message buffer */
    typedef std::back_insert_iterator<buffer_type> output_iterator;

    /** A range of iterators for input */
    typedef std::pair<const_iterator, const_iterator> const_range;

    /** Length type for the message */
    typedef uinteger size_type;

public:
    /**
     * @brief Construct message for reading from the stream
     */
    message();

    /**
     * @brief Construct message for sending to the backend
     *
     * The tag must be one of allowed for the frontend.
     *
     * @param tag Message type tag
     * @param room Bytes about to be written, when they are known: they are asked for at once
     */
    explicit message(message_tag tag, std::size_t room = 0);

    /**
     * @brief Message is noncopyable
     */
    message(message const &) = delete;

    /**
     * @brief Message is move-only
     *
     * @param msg Message to move from
     */
    message(message &&msg);

    /**
     * @brief Get the message tag
     *
     * @return message_tag PostgreSQL message tag
     */
    message_tag tag() const;

    /**
     * @brief Get the message length encoded in payload
     *
     * @return size_type Length in bytes (bytes 1-4)
     */
    size_type length() const;

    /**
     * @brief Get size of payload, minus 1 (for the tag)
     *
     * When reading from stream, it must match the length
     *
     * @return size_t Payload size in bytes
     */
    size_t size() const;

    /**
     * @brief Get full size of buffer including the tag
     *
     * @return size_t Total buffer size in bytes
     */
    size_t buffer_size() const;

    /**
     * @brief Get a pair of iterators for constructing buffer
     *
     * Used for writing the message into the network stream
     *
     * @return const_range Iterators for the full buffer
     */
    const_range buffer() const;

    /**
     * @brief Get iterator to current read position
     *
     * @return const_iterator Iterator to current read position
     */
    const_iterator input() const;

    /**
     * @brief Get an iterator for writing into the buffer
     *
     * @return output_iterator Output iterator for the buffer
     */
    output_iterator output();

    //@{
    /** @name Stream read interface */
    /**
     * Move the read iterator to the beginning of actual payload
     */
    void reset_read();

    /**
     * @brief Skip any unread payload bytes (safe no-op after full parse)
     *
     * Use for handlers that do not decode the full body (e.g. unsupported message types)
     * so invariants stay clear; framing already consumed the TCP message.
     */
    void discard_remaining() noexcept;

    /**
     * @brief View the unread payload bytes without consuming them.
     * @return A string_view over the bytes from the current read position to the end of
     *         the message body; empty when fully read. Valid while this message is alive.
     *         Used for opaque payloads such as COPY data (`CopyData`).
     */
    std::string_view remaining() const noexcept;

    /**
     * Read a byte from the message buffer
     * @param c the char
     * @return true if the operation was successful
     */
    bool read(char &);

    /**
     * Read a two-byte integer from the message buffer
     * @param v the integer
     * @return true if the operation was successful
     */
    bool read(smallint &);

    /**
     * Read a 4-byte integer from the message buffer
     * @param v the integer
     * @return true if the operation was successful
     */
    bool read(integer &);

    /**
     * Read a null-terminated string from the message buffer
     * @param s the string
     * @return true if the operation was successful
     */
    bool read(std::string &);

    /**
     * Read n bytes from message to the string.
     * @param s the string
     * @param n nubmer of bytes
     * @return true if the operation was successful
     */
    bool read(std::string &, size_t n);

    /**
     * Read field description from the message buffer
     * @param fd field description
     * @return true if the operation was successful
     */
    bool read(field_description &fd);

    /**
     * @brief Read data row from the message buffer
     * @param row data row
     * @return true if the operation was successful
     */
    bool read(row_data &row);

    /**
     * @brief Read a notice or error message form the message buffer
     * @param notice
     * @return true if the operation was successful
     */
    bool read(notice_message &notice);
    //@}

    //@{
    /** @name Stream write interface */
    /**
     * Write char to the message buffer
     * @param c the char
     */
    void write(char);

    /**
     * Write a 2-byte integer to the message buffer
     * @param v the integer
     */
    void write(smallint);

    /**
     * Write a 4-byte integer to the message buffer
     * @param v the integer
     */
    void write(integer);

    /**
     * Write a text the protocol ends with a null byte, and that byte (Huly QB-1284).
     * @param text the text
     * @param what what it is, for the refusal: "the query", "the statement's name"
     * @throw error::client_error naming it: `null_byte_in()`, or more bytes than the message's length can say. Nothing is
     *        written then
     */
    void write(std::string_view text, char const *what);

    /**
     * Write a string to the message buffer.
     * Includes terminating '\0'
     * @param s the string
     */
    void
    write(std::string const &s) {
        write(s, "a text of the message");
    }

    /**
     * Write a string view to the message buffer as RAW bytes (no terminating '\0',
     * unlike write(std::string const&)). Use for length-prefixed or opaque payloads
     * such as SASL data and COPY `CopyData`.
     * @param s the bytes to append
     * @param what what they are, for the refusal
     * @throw error::client_error naming them, when they are more than the message's length can say; nothing is written then
     */
    void write_sv(std::string_view s, char const *what = "the data");

    /**
     * Pack another message into this one.
     * Copies the buffer, doesn't preserve the other message.
     * @param m
     */
    void pack(message const &);
    //@}

    /**
     * Get the set of allowed message tags for frontend
     */
    static tag_set_type const &frontend_tags();

    /**
     * Get the set of allowed message tags for backend
     */
    static tag_set_type const &backend_tags();

    /**
     * @brief Why a message cannot carry @p text where the protocol ends a text with a null byte -- it holds one --, naming it
     *        by @p what and saying where; empty when it can.
     */
    [[nodiscard]] static std::string null_byte_in(std::string_view text, std::string_view what);

private:
    template <typename IO_>
    friend class qb::protocol::pgsql;

    static constexpr std::size_t initial_capacity = 256;
    /// What the length field of a message can say: a signed 32-bit count of the bytes after its tag.
    static constexpr std::size_t max_length = std::numeric_limits<integer>::max();

    /// Throws when `more` bytes would take the message past `max_length`, naming them.
    void check_room(std::size_t more, char const *what) const;

    /// Room for `more` bytes, asked for once and growing as a vector does: an exact reserve before each text makes every one
    /// of them move all that is already written.
    void make_room(std::size_t more);

    // A frame that is here whole, its header validated by the framer: the message owns a copy of it.
    template <typename It>
    message(It first, It last)
        : payload(first, last)
        , packed_(false) {}

    mutable buffer_type payload;
    const_iterator      curr_;
    bool                packed_;
};

/** @brief Shared pointer to message */
typedef std::shared_ptr<message> message_ptr;

/**
 * @brief Data row from a query result
 *
 * Represents a row of data returned from a PostgreSQL query,
 * providing access to individual field values. The row data is stored
 * in binary format as received from the server, with support for
 * handling NULL values and converting field data to appropriate types.
 */
struct row_data {
    /** @brief Buffer type for raw field data */
    typedef std::vector<byte> data_buffer;
    /** @brief Iterator type for data buffer */
    typedef data_buffer::const_iterator const_data_iterator;
    /** @brief Range of iterators for a field's data */
    typedef std::pair<const_data_iterator, const_data_iterator> data_buffer_bounds;

    /** @brief Type for field index and count */
    typedef uint16_t size_type;
    /** @brief Type for field offsets within data buffer */
    typedef std::vector<integer> offsets_type;
    /** @brief Type for tracking which fields are NULL
     * OPTIMIZED: Changed from std::set to std::vector<bool> (bitmap) (P0-4 fix)
     * std::set has O(log n) lookup and high memory overhead per element
     * std::vector<bool> is bit-packed with O(1) lookup and minimal memory
     */
    typedef std::vector<bool> null_map_type;

    /** @brief Field offsets within the data buffer */
    offsets_type offsets;
    /** @brief Raw field data */
    data_buffer data;
    /** @brief Set of indices for NULL fields */
    null_map_type null_map;

    /** @brief Default constructor */
    row_data() = default;

    /** @brief Move constructor */
    row_data(row_data &&) = default;

    /** @brief Move assignment operator */
    row_data &operator=(row_data &&) = default;

    /**
     * @brief Get the number of fields in the row
     *
     * @return size_type Number of fields
     */
    size_type size() const;

    /**
     * @brief Check if the row is empty (has no fields)
     *
     * @return bool True if the row is empty
     */
    bool empty() const;

    /**
     * @brief Check if a field contains NULL
     *
     * @param index Field index (0-based)
     * @return true if the value in the field is null
     * @throw std::out_of_range if the index is out of range
     */
    bool is_null(size_type index) const;

    /**
     * @brief Get iterators to the raw data for a field
     *
     * @param index Field index (0-based)
     * @return data_buffer_bounds Pair of iterators to the field data
     * @throw std::out_of_range if the index is out of range
     * @throw value_is_null if the field is null
     */
    data_buffer_bounds field_buffer_bounds(size_type index) const;

    /**
     * @brief Get a field_buffer object for a field
     *
     * The field_buffer can be used with type conversion functions
     *
     * @param index Field index (0-based)
     * @return field_buffer Field buffer for value conversion
     * @throw std::out_of_range if the index is out of range
     * @throw value_is_null if the field is null
     */
    field_buffer field_data(size_type index) const;

    /**
     * @brief Read a field at once: whether it is NULL, and its bytes in the row
     *
     * @param index Field index (0-based)
     * @param bytes The field's bytes, which live as the row does; untouched for a NULL
     * @return false for a NULL
     * @throw std::out_of_range if the index is out of range
     */
    bool
    read(size_type index, std::span<const byte> &bytes) const {
        if (index >= offsets.size()) [[unlikely]]
            check_index(index);
        if (null_map[index])
            return false;
        const std::size_t begin = offsets[index];
        const std::size_t end   = index + 1u == offsets.size() ? data.size() : offsets[index + 1u];
        bytes                   = std::span<const byte>(data).subspan(begin, end - begin);
        return true;
    }

    /**
     * @brief Swap contents with another row_data
     *
     * @param rhs Other row_data to swap with
     */
    void swap(row_data &rhs);

private:
    /**
     * @brief Check if field index is valid
     *
     * @param index Field index to check
     * @throw std::out_of_range if the index is out of range
     */
    void check_index(size_type index) const;
};

/**
 * @brief Notice or error message from PostgreSQL server
 *
 * Contains various fields describing a notice or error message from
 * the PostgreSQL server, structured according to the protocol.
 * Each field is identified by a single-byte field code.
 *
 * @see https://www.postgresql.org/docs/current/protocol-error-fields.html
 */
struct notice_message : ::qb::pg::server_error_fields {
    // The fields are the public ::qb::pg::server_error_fields, one per protocol field code
    // (S V C M D H P p q W s t c d n F L R): one definition, decoded here and kept whole by a
    // server error (db_error::server_fields()) or handed to database::on_notice (Huly QB-108).

    /**
     * @brief Check if the notice contains a field
     *
     * @param code Field code character (see PostgreSQL protocol docs)
     * @return bool True if the field exists and has a value
     */
    bool has_field(char code) const;

    /**
     * @brief Get reference to a field by its code
     *
     * @param code Field code character
     * @return std::string& Reference to the field value
     */
    std::string &field(char code);
};

/**
 * @brief Output stream operator for notice_message
 *
 * @param os Output stream
 * @param notice Notice message to output
 * @return std::ostream& Reference to the output stream
 */
std::ostream &operator<<(std::ostream &, notice_message const &);

/**
 * @brief Command completion message
 *
 * Contains information about a completed SQL command,
 * including the command tag (e.g., "SELECT", "INSERT", etc.)
 * and the number of rows affected or returned.
 */
struct command_complete {
    std::string command_tag; /**< Command tag with completion info (e.g., "SELECT 10") */
};

} // namespace detail
} // namespace pg
} // namespace qb
