/**
 * @file pg_notify_sql.cpp
 * @brief Safe SQL builders for PostgreSQL LISTEN / UNLISTEN / NOTIFY
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#include "./pg_notify_sql.h"
#include "./protocol.h"

namespace qb::pg::detail {

namespace {

void
append_identifier(std::string &sql, std::string_view ident) {
    sql.push_back('"');
    for (auto quote = ident.find('"'); quote != std::string_view::npos; quote = ident.find('"')) {
        sql.append(ident.substr(0, quote)).append("\"\"");
        ident.remove_prefix(quote + 1);
    }
    sql.append(ident).push_back('"');
}

void
append_string_literal(std::string &sql, std::string_view s) {
    // Dollar-quoted content is literal even when a multibyte character ends in
    // the byte value of a backslash. Check the completed literal: a payload
    // ending in "$qb_notify" would otherwise borrow the closing '$' and end early.
    std::string       delimiter = "$qb_notify$";
    const std::size_t at        = sql.size();
    for (std::size_t suffix = 1;; ++suffix) {
        sql.resize(at);
        sql.reserve(at + s.size() + 2 * delimiter.size());
        sql.append(delimiter).append(s).append(delimiter);
        if (sql.find(delimiter, at + delimiter.size()) == at + delimiter.size() + s.size())
            return;
        delimiter = "$qb_notify_" + std::to_string(suffix) + "$";
    }
}

} // namespace

std::string
quote_notify_identifier(std::string_view ident) {
    std::string out;
    out.reserve(ident.size() + 2);
    append_identifier(out, ident);
    return out;
}

std::string
quote_notify_string_literal(std::string_view s) {
    std::string out;
    append_string_literal(out, s);
    return out;
}

namespace {

/// Refuses a text the statement would quote where it holds a null byte, by what the caller gave it as (Huly QB-1284): the
/// statement is one text of the protocol, which a null byte ends.
void
refuse_null_byte(std::string_view text, std::string_view what) {
    if (const auto refusal = message::null_byte_in(text, what); !refusal.empty()) [[unlikely]]
        throw error::client_error{refusal};
}

} // namespace

std::string
build_listen_sql(std::string_view channel) {
    if (channel.empty())
        throw error::client_error{"LISTEN channel name cannot be empty"};
    refuse_null_byte(channel, "the LISTEN channel name");
    return std::string("LISTEN ") + quote_notify_identifier(channel);
}

std::string
build_unlisten_sql(std::string_view channel) {
    if (channel.empty())
        throw error::client_error{"UNLISTEN channel name cannot be empty"};
    refuse_null_byte(channel, "the UNLISTEN channel name");
    return std::string("UNLISTEN ") + quote_notify_identifier(channel);
}

std::string
build_notify_sql(std::string_view channel, std::string_view payload) {
    if (channel.empty())
        throw error::client_error{"NOTIFY channel name cannot be empty"};
    if (payload.size() >= notify_payload_max_bytes)
        throw error::client_error{"NOTIFY payload exceeds maximum length"};
    refuse_null_byte(channel, "the NOTIFY channel name");
    refuse_null_byte(payload, "the NOTIFY payload");
    std::string sql;
    sql.reserve(channel.size() + payload.size() + 33); // the words, the quotes and the two delimiters
    sql.append("NOTIFY ");
    append_identifier(sql, channel);
    if (!payload.empty()) {
        sql.append(", ");
        append_string_literal(sql, payload);
    }
    return sql;
}

} // namespace qb::pg::detail
