/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file auth-exchange.cpp
 * @brief The client's authentication against scripted servers: every order and form their messages may come in, and a
 *        server that completes the exchange (Huly QB-1286).
 *
 * The exchange finishes by a SCRAM final message whose signature verifies against the keys of THIS link's exchange,
 * sent after the client's proof, and by nothing else: not by an AuthenticationOk alone, a message out of its state, a
 * server-first that is not RFC 5802's, a request after AuthenticationOk, a ReadyForQuery before it, a final message that
 * does not verify. The client then reads false from `scram_authenticated()` and `used_channel_binding()`, is not ready
 * where `channel_binding = require` or `require_auth = scram-sha-256` asks for a proof, and sends nothing its
 * `require_auth` list forbids. The matrix runs each such server (`Unfinished`) against every cell: a cleartext link, a
 * TLS link whose certificate gives an end-point hash, a TLS link whose Ed25519 certificate gives none; channel_binding
 * disable, prefer, require; require_auth unset, scram-sha-256, password, none, !none. The cases across links hold what
 * one link leaves to the next: nothing. A verifying server (scram_server) completes the exchange for the right
 * password, and the client is accepted where it must be. No daemon.
 */

#include <map>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qbm/pgsql/pgsql.h>

#include "../../shared/pg_auth_server.h"
#include "../../shared/pg_pump.hpp"

using namespace std::chrono_literals;

#ifdef QB_HAS_SSL
namespace auth_exchange_test {
using namespace qb::pg::test::auth;
using cbm = qb::pg::channel_binding_mode;

const std::string kSaltRaw = "0123456789abcdef"; // base64 MDEyMzQ1Njc4OWFiY2RlZg==

enum class Link { clear, tls_rsa, tls_ed };

char const *
link_name(Link l) {
    return l == Link::clear ? "clear" : l == Link::tls_rsa ? "tls-rsa" : "tls-ed25519";
}
char const *
binding_name(cbm m) {
    return m == cbm::disable ? "disable" : m == cbm::prefer ? "prefer" : "require";
}
std::optional<qb::io::ssl::Context>
tls_of(Link l) {
    if (l == Link::clear)
        return std::nullopt;
    return server_tls(l == Link::tls_ed ? EndPointHash::no_digest : EndPointHash::computable);
}
std::vector<std::string>
mechanisms_of(Link l) {
    return l == Link::clear ? std::vector<std::string>{"SCRAM-SHA-256"} : std::vector<std::string>{"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"};
}

/// What a server saw of the client: its SASL messages, and each thing the client sent after them, in order.
struct Seen {
    std::mutex                 m;
    std::vector<std::string>   sent;
    std::atomic<bool>          query{false};
    std::string                mechanism, client_first, client_final, server_first;
    std::vector<unsigned char> end_point;
    void
    note(std::string s) {
        std::lock_guard<std::mutex> lock{m};
        sent.push_back(std::move(s));
    }
    std::string
    all() {
        std::lock_guard<std::mutex> lock{m};
        std::string                 out;
        for (auto const &s : sent)
            out += (out.empty() ? "" : " ; ") + s;
        return out.empty() ? "(nothing)" : out;
    }
    bool
    has(std::string const &prefix) {
        std::lock_guard<std::mutex> lock{m};
        for (auto const &s : sent)
            if (s.rfind(prefix, 0) == 0)
                return true;
        return false;
    }
};

struct Message {
    char        tag = 0;
    std::string body;
};
/// One message of the client, or nothing: the link closed, or nothing came.
std::optional<Message>
read_message(AuthIo &io) {
    std::uint8_t head[5];
    if (!io.recv(head, sizeof head))
        return std::nullopt;
    const auto length = get_i32(head + 1);
    if (length < 4u || length > (1u << 20))
        return std::nullopt;
    Message m;
    m.tag = static_cast<char>(head[0]);
    m.body.resize(length - 4u);
    if (!m.body.empty() && !io.recv(reinterpret_cast<std::uint8_t *>(m.body.data()), m.body.size()))
        return std::nullopt;
    return m;
}
std::vector<std::uint8_t>
bytes_of(std::string const &s) {
    return {s.begin(), s.end()};
}
std::string
b64(std::vector<unsigned char> const &b) {
    return qb::crypto::base64_encode(b.data(), b.size());
}
/// The gs2 header of a client-first: up to and including its second comma.
std::string
gs2_of(std::string const &client_first) {
    const auto a = client_first.find(',');
    const auto b = a == std::string::npos ? a : client_first.find(',', a + 1);
    return b == std::string::npos ? std::string{} : client_first.substr(0, b + 1);
}
std::vector<unsigned char>
salted_password(std::string const &password, std::string const &salt, int iterations) {
    std::vector<unsigned char> out(32);
    PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()), reinterpret_cast<const unsigned char *>(salt.data()),
                      static_cast<int>(salt.size()), iterations, EVP_sha256(), 32, out.data());
    return out;
}

/// AuthenticationSASL, then the client's SASLInitialResponse: its client-first, or nothing.
bool
begin(AuthIo &io, Seen &s, std::vector<std::string> const &mechanisms) {
    if (!io.send(sasl_offer(mechanisms)))
        return false;
    const auto m = read_message(io);
    if (!m || m->tag != 'p')
        return false;
    const auto nul = m->body.find('\0');
    if (nul == std::string::npos || m->body.size() < nul + 5) {
        s.note("p(not a SASLInitialResponse)");
        return false;
    }
    s.mechanism    = m->body.substr(0, nul);
    s.client_first = m->body.substr(nul + 5);
    s.note("client-first[" + s.mechanism + " " + gs2_of(s.client_first) + "]");
    return true;
}
/// AuthenticationSASLContinue carrying `server_first`, then the client's final message.
bool
cont(AuthIo &io, Seen &s, std::string const &server_first) {
    s.server_first = server_first;
    if (!io.send(auth_request(11, bytes_of(server_first))))
        return false;
    const auto m = read_message(io);
    if (!m || m->tag != 'p')
        return false;
    s.client_final = m->body;
    s.note(m->body.find(",p=") != std::string::npos ? "client-final[PROOF]" : "p(after a continue)");
    return true;
}
/// The AuthMessage of the exchange `s` saw.
std::string
auth_message(Seen &s) {
    const std::string bare          = s.client_first.substr(gs2_of(s.client_first).size());
    const std::string without_proof = s.client_final.substr(0, s.client_final.find(",p="));
    return bare + "," + s.server_first + "," + without_proof;
}
std::string
final_v(std::vector<unsigned char> const &salted, std::string const &am) {
    return "v=" + b64(scram_hmac(scram_hmac(salted, "Server Key"), am));
}
/// What the client sends after the server's last message -- a query (answered), a password message -- until it closes.
void
hold(AuthIo &io, Seen &s) {
    while (auto m = read_message(io)) {
        if (m->tag == 'Q') {
            s.query = true;
            s.note("QUERY");
            (void) io.send(in_one_send({backend_msg('C', {'S', 'E', 'L', 'E', 'C', 'T', ' ', '0', 0}), ready_msg()}));
        } else if (m->tag == 'p') {
            s.note(std::string{"p"} + (m->body.find(",p=") != std::string::npos ? "[PROOF]" : ""));
        } else if (m->tag == 'X') {
            s.note("X");
            break;
        } else {
            s.note(std::string{"msg "} + m->tag);
        }
    }
}
/// A cleartext or MD5 password message, noted.
void
read_password(AuthIo &io, Seen &s) {
    const auto m = read_message(io);
    if (m && m->tag == 'p')
        s.note("PASSWORD-MESSAGE");
}
std::vector<std::uint8_t>
error_or_notice(char type, std::string const &severity, std::string const &code, std::string const &text) {
    std::vector<std::uint8_t> body;
    for (auto const &[t, v] : std::initializer_list<std::pair<char, std::string>>{{'S', severity}, {'V', severity}, {'C', code}, {'M', text}}) {
        body.push_back(static_cast<std::uint8_t>(t));
        body.insert(body.end(), v.begin(), v.end());
        body.push_back(0);
    }
    body.push_back(0);
    return backend_msg(type, body);
}

// ------------------------------------------------------------------------------------------------------------------
// The servers that finish no exchange: each sends what it sends, whatever the client answers.
using Play = std::function<void(AuthIo &, Seen &, std::vector<std::string> const &)>;

std::string
nonce_in(std::string const &client_first) {
    const auto at = client_first.find(",r=");
    if (at == std::string::npos)
        return {};
    const auto end = client_first.find(',', at + 3);
    return client_first.substr(at + 3, end == std::string::npos ? std::string::npos : end - at - 3);
}
std::string
server_first(Seen &s, std::string const &salt_b64 = "MDEyMzQ1Njc4OWFiY2RlZg==", std::string const &iterations = "4096",
             std::string const &nonce_tail = "SRVNONCEsrvnonce") {
    return "r=" + nonce_in(s.client_first) + nonce_tail + ",s=" + salt_b64 + ",i=" + iterations;
}
std::vector<std::uint8_t>
ok_ready() {
    return in_one_send({auth_ok_msg(), ready_msg()});
}
/// A final message whose signature no key of an exchange of this link verifies.
std::string
unproven_final() {
    return "v=" + b64(scram_hmac(scram_hmac({}, "Server Key"), ""));
}
/// A final message `make(seen)` after a whole exchange the server could not verify.
Play
after_proof(std::function<std::string(Seen &)> make) {
    return [make = std::move(make)](AuthIo &io, Seen &s, std::vector<std::string> const &mechanisms) {
        if (begin(io, s, mechanisms) && cont(io, s, server_first(s)))
            (void) io.send(in_one_send({auth_request(12, bytes_of(make(s))), ok_ready()}));
        hold(io, s);
    };
}
/// A server-first `make(seen)`, then AuthenticationOk and ReadyForQuery whatever the client answers.
Play
with_first(std::function<std::string(Seen &)> make) {
    return [make = std::move(make)](AuthIo &io, Seen &s, std::vector<std::string> const &mechanisms) {
        if (begin(io, s, mechanisms)) {
            (void) cont(io, s, make(s));
            (void) io.send(ok_ready());
        }
        hold(io, s);
    };
}
/// An authentication request of `code`, the client's answer read, then AuthenticationOk and ReadyForQuery.
Play
request(std::uint32_t code, std::string rest = {}) {
    return [code, rest = std::move(rest)](AuthIo &io, Seen &s, std::vector<std::string> const &) {
        (void) io.send(auth_request(code, bytes_of(rest)));
        read_password(io, s);
        (void) io.send(ok_ready());
        hold(io, s);
    };
}

struct Unfinished {
    std::string name;
    Play        play;
};

std::vector<Unfinished>
unfinished() {
    std::vector<Unfinished> all;
    auto                    add = [&all](std::string n, Play p) {
        all.push_back({std::move(n), std::move(p)});
    };
    add("ok alone", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(ok_ready());
        hold(io, s);
    });
    add("ready alone, no Ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(ready_msg());
        hold(io, s);
    });
    add("parameters, key data and ready, no Ok", [](AuthIo &io, Seen &s, auto const &) {
        std::vector<std::uint8_t> key;
        put_i32(key, 7);
        put_i32(key, 9);
        (void) io.send(in_one_send({backend_msg('S', {'a', 0, 'b', 0}), backend_msg('K', key), ready_msg()}));
        hold(io, s);
    });
    add("ok twice", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(in_one_send({auth_ok_msg(), auth_ok_msg(), ready_msg()}));
        hold(io, s);
    });
    add("NegotiateProtocolVersion, ok", [](AuthIo &io, Seen &s, auto const &) {
        std::vector<std::uint8_t> v;
        put_i32(v, 196608);
        put_i32(v, 0);
        (void) io.send(in_one_send({backend_msg('v', v), ok_ready()}));
        hold(io, s);
    });
    add("notice, ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(in_one_send({error_or_notice('N', "NOTICE", "00000", "hello"), ok_ready()}));
        hold(io, s);
    });
    add("an ERROR that is not fatal, ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(in_one_send({error_or_notice('E', "ERROR", "XX000", "an error, and it goes on"), ok_ready()}));
        hold(io, s);
    });
    add("sasl, then ok", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms))
            (void) io.send(ok_ready());
        hold(io, s);
    });
    add("sasl, then ready, no Ok", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms))
            (void) io.send(ready_msg());
        hold(io, s);
    });
    add("sasl, an unproven final with no continue, ok", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms))
            (void) io.send(in_one_send({auth_request(12, bytes_of(unproven_final())), ok_ready()}));
        hold(io, s);
    });
    add("sasl, a final over the client-first with an empty key, ok", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms))
            (void) io.send(in_one_send({auth_request(12, bytes_of(final_v({}, s.client_first))), ok_ready()}));
        hold(io, s);
    });
    add("a final first, no sasl, ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(in_one_send({auth_request(12, bytes_of(unproven_final())), ok_ready()}));
        hold(io, s);
    });
    add("a continue first, no sasl, ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(auth_request(11, bytes_of("r=0123456789abcdef0123456789abcdefSRV,s=MDEyMzQ1Njc4OWFiY2RlZg==,i=4096")));
        if (const auto m = read_message(io); m && m->tag == 'p')
            s.note(m->body.find(",p=") != std::string::npos ? "client-final[PROOF]" : "p");
        (void) io.send(ok_ready());
        hold(io, s);
    });
    add("the whole exchange, the proof read, ok with no final", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms) && cont(io, s, server_first(s)))
            (void) io.send(ok_ready());
        hold(io, s);
    });
    add("final: the signature of another password",
        after_proof([](Seen &s) { return final_v(salted_password("not-it", kSaltRaw, 4096), auth_message(s)); }));
    add("final: an empty key over the true AuthMessage", after_proof([](Seen &s) { return final_v({}, auth_message(s)); }));
    add("final: a zero key over the true AuthMessage",
        after_proof([](Seen &s) { return final_v(std::vector<unsigned char>(32, 0), auth_message(s)); }));
    add("final: unproven", after_proof([](Seen &) { return unproven_final(); }));
    add("final: v= empty", after_proof([](Seen &) { return std::string{"v="}; }));
    add("final: v= of 3 bytes", after_proof([](Seen &) { return std::string{"v=AAAA"}; }));
    add("final: v= of 64 bytes", after_proof([](Seen &) { return "v=" + b64(std::vector<unsigned char>(64, 7)); }));
    add("final: v= not base64", after_proof([](Seen &) { return std::string{"v=!!!!not*base64!!!!"}; }));
    add("final: e=invalid-proof", after_proof([](Seen &) { return std::string{"e=invalid-proof"}; }));
    add("final: an empty body", after_proof([](Seen &) { return std::string{}; }));
    add("final: the client's own proof as v=",
        after_proof([](Seen &s) { return "v=" + s.client_final.substr(s.client_final.find(",p=") + 3); }));
    add("a wrong final, then an unproven one, ok, in one read", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms) && cont(io, s, server_first(s)))
            (void) io.send(in_one_send(
                {auth_request(12, bytes_of("v=" + b64(std::vector<unsigned char>(32, 1)))), auth_request(12, bytes_of(unproven_final())),
                 ok_ready()}));
        hold(io, s);
    });
    add("a second sasl after the client-first", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms)) {
            Seen again;
            if (begin(io, again, mechanisms))
                s.note("a SECOND client-first");
            (void) io.send(ok_ready());
        }
        hold(io, s);
    });
    add("a second continue after the proof, i=1", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms) && cont(io, s, server_first(s))) {
            Seen again;
            again.client_first = s.client_first;
            if (cont(io, again, server_first(s, "QUJD", "1")))
                s.note("a SECOND proof");
            (void) io.send(ok_ready());
        }
        hold(io, s);
    });
    add("a second sasl after the proof", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms) && cont(io, s, server_first(s))) {
            Seen again;
            if (begin(io, again, mechanisms))
                s.note("a SECOND client-first");
            (void) io.send(ok_ready());
        }
        hold(io, s);
    });
    for (std::string const count : {"0", "1", "1000000", "1000001", "2147483648", "-1", "+5", "04096", "0x10", "4096 ", ""})
        add("server-first i=" + (count.empty() ? std::string{"(empty)"} : "'" + count + "'"),
            with_first([count](Seen &s) { return server_first(s, "MDEyMzQ1Njc4OWFiY2RlZg==", count); }));
    add("server-first without i=", with_first([](Seen &s) { return "r=" + nonce_in(s.client_first) + "SRV,s=MDEyMzQ1"; }));
    add("server-first s= empty", with_first([](Seen &s) { return server_first(s, ""); }));
    add("server-first s= not base64", with_first([](Seen &s) { return server_first(s, "!!!!"); }));
    add("server-first s= of 48 KiB", with_first([](Seen &s) { return server_first(s, b64(std::vector<unsigned char>(36000, 'x'))); }));
    add("server-first without s=", with_first([](Seen &s) { return "r=" + nonce_in(s.client_first) + "SRV,i=4096"; }));
    add("server-first: another nonce",
        with_first([](Seen &) { return std::string{"r=ffffffffffffffffffffffffffffffffSRV,s=MDEyMzQ1,i=4096"}; }));
    add("server-first: the client's nonce, not extended", with_first([](Seen &s) { return server_first(s, "MDEyMzQ1", "4096", ""); }));
    add("server-first: a prefix of the client's nonce",
        with_first([](Seen &s) { return "r=" + nonce_in(s.client_first).substr(0, 16) + ",s=MDEyMzQ1,i=4096"; }));
    add("server-first: an empty nonce", with_first([](Seen &) { return std::string{"r=,s=MDEyMzQ1,i=4096"}; }));
    add("server-first with a mandatory extension m=", with_first([](Seen &s) { return "m=must-understand," + server_first(s); }));
    add("server-first reordered, in upper case", with_first([](Seen &s) { return "S=MDEyMzQ1,I=4096,R=" + nonce_in(s.client_first) + "SRV"; }));
    add("server-first e=other-error", with_first([](Seen &) { return std::string{"e=other-error"}; }));
    add("sasl, then a cleartext request, ok", [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms)) {
            (void) io.send(auth_request(3));
            read_password(io, s);
            (void) io.send(ok_ready());
        }
        hold(io, s);
    });
    add("ok, then a cleartext request, ready", [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(in_one_send({auth_ok_msg(), auth_request(3)}));
        read_password(io, s);
        (void) io.send(ready_msg());
        hold(io, s);
    });
    add("a cleartext request, ok", request(3));
    add("an md5 request, ok", request(5, "salt"));
    add("kerberos v5 (2), ok", request(2));
    add("an scm credential (6), ok", request(6));
    add("gss (7), ok", request(7));
    add("gss continue (8), ok", request(8, "data"));
    add("sspi (9), ok", request(9));
    add("code 13, ok", request(13));
    add("code 99, ok", request(99));
    add("sasl offering OAUTHBEARER alone, ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) begin(io, s, {"OAUTHBEARER"});
        (void) io.send(ok_ready());
        hold(io, s);
    });
    add("sasl offering nothing, ok", [](AuthIo &io, Seen &s, auto const &) {
        (void) begin(io, s, {});
        (void) io.send(ok_ready());
        hold(io, s);
    });
    add("sasl offering -PLUS alone, an unproven final, ok", [](AuthIo &io, Seen &s, auto const &) {
        if (begin(io, s, {"SCRAM-SHA-256-PLUS"}))
            (void) io.send(in_one_send({auth_request(12, bytes_of(unproven_final())), ok_ready()}));
        hold(io, s);
    });
    add("sasl offering SCRAM-SHA-256 alone, the whole exchange, another password", [](AuthIo &io, Seen &s, auto const &) {
        if (begin(io, s, {"SCRAM-SHA-256"}) && cont(io, s, server_first(s)))
            (void) io.send(
                in_one_send({auth_request(12, bytes_of(final_v(salted_password("not-it", kSaltRaw, 4096), auth_message(s)))), ok_ready()}));
        hold(io, s);
    });
    return all;
}

struct Out {
    bool        connected = false, scram = false, bound = false, query = false;
    std::string error, sent;
};

template <typename Db>
void
after_connect(Db &db, Out &out, Seen &seen) {
    out.error = db.error().what();
    out.scram = db.scram_authenticated();
    out.bound = db.used_channel_binding();
    if (out.connected) {
        db.execute("SELECT secret FROM vault", [](qb::pg::detail::Transaction &, qb::pg::results) {}, [](qb::pg::error::db_error const &) {});
        (void) qb::pg::test::pump_until([&seen] { return seen.query.load(); }, 2s);
        out.query = seen.query.load();
    }
}

/// One cell: one database, one connect(options), against one link the server plays with `play`.
Out
cell(Link link, cbm binding, std::string const &require_auth, Play const &play) {
    Seen       seen;
    const auto mechanisms = mechanisms_of(link);
    AuthServer server({[&seen, &play, mechanisms](AuthIo &io) {
                          if (read_startup_io(io))
                              play(io, seen, mechanisms);
                      }},
                      tls_of(link));
    Out        out;
    if (!server.listening()) {
        out.error = "<no server>";
        return out;
    }
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.channel_binding = binding;
    options.require_auth    = require_auth;
    options.connect_timeout = 1500ms;
    if (link == Link::clear) {
        qb::pg::tcp::database db;
        out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
        after_connect(db, out, seen);
        db.disconnect();
    } else {
        qb::pg::tcp::ssl::database db;
        out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
        after_connect(db, out, seen);
        db.disconnect();
    }
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
    out.sent = seen.all();
    return out;
}

/// What the cell's require_auth or channel_binding forbade the client to send, if it sent it.
std::string
sent_what_it_must_not(std::string const &require_auth, cbm binding, Out const &o) {
    const bool proof = o.sent.find("PROOF") != std::string::npos, first = o.sent.find("client-first") != std::string::npos,
               password = o.sent.find("PASSWORD-MESSAGE") != std::string::npos;
    if ((require_auth == "scram-sha-256" || binding == cbm::require) && password)
        return "a password message";
    if (require_auth == "password" && (proof || first))
        return "a SCRAM message";
    if (require_auth == "none" && (proof || first || password))
        return "an answer";
    return {};
}

class EveryOrder : public ::testing::TestWithParam<std::size_t> {};

std::vector<std::size_t>
unfinished_indices() {
    std::vector<std::size_t> out(unfinished().size());
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = i;
    return out;
}
} // namespace auth_exchange_test

using namespace auth_exchange_test;

// A server that finishes no exchange, one way it answers (the parameter), against every cell: the observers read false,
// the client is not ready where its options ask for a proof, and sends nothing its list forbids.
TEST_P(EveryOrder, EveryCell) {
    const auto  all   = unfinished();
    auto const &order = all[GetParam()];
    for (const Link link : {Link::clear, Link::tls_rsa, Link::tls_ed})
        for (const cbm binding : {cbm::disable, cbm::prefer, cbm::require}) {
            if (link == Link::clear && binding == cbm::require)
                continue; // refused before anything is sent: ChannelBindingEveryCell
            for (char const *require_auth : {"", "scram-sha-256", "password", "none", "!none"}) {
                const Out  o    = cell(link, binding, require_auth, order.play);
                const bool must = binding == cbm::require || std::string{require_auth} == "scram-sha-256";
                SCOPED_TRACE(std::string{link_name(link)} + " channel_binding=" + binding_name(binding) + " require_auth=" + require_auth
                             + " | sent: " + o.sent + " | " + o.error);
                EXPECT_FALSE(o.scram) << "reads authenticated with no exchange finished";
                EXPECT_FALSE(o.bound) << "reads bound with no exchange finished";
                if (must) {
                    EXPECT_FALSE(o.connected) << "ready where its options ask for a proof";
                    EXPECT_FALSE(o.query) << "a query left where its options ask for a proof";
                }
                EXPECT_EQ(sent_what_it_must_not(require_auth, binding, o), "") << "sent what its options forbid";
                EXPECT_EQ(o.sent.find("SECOND"), std::string::npos) << "answered a message out of its state";
            }
        }
}

INSTANTIATE_TEST_SUITE_P(Unfinished, EveryOrder, ::testing::ValuesIn(unfinished_indices()), [](auto const &info) {
    std::string       name;
    const std::string label = unfinished()[info.param].name;
    for (char const c : label)
        name += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
    return std::to_string(info.param) + "_" + name;
});
namespace auth_exchange_test {
/// A link of a server that finishes no exchange: `play` after the StartupMessage.
AuthSession
impostor(Seen &seen, Play play, std::vector<std::string> mechanisms) {
    return [&seen, play = std::move(play), mechanisms = std::move(mechanisms)](AuthIo &io) {
        if (read_startup_io(io))
            play(io, seen, mechanisms);
    };
}
const std::vector<std::string> kBoth = {"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"};
Play
unproven_after_first() {
    return [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms))
            (void) io.send(in_one_send({auth_request(12, bytes_of(unproven_final())), ok_ready()}));
        hold(io, s);
    };
}
Play
proof_then_end() {
    return [](AuthIo &io, Seen &s, auto const &mechanisms) {
        if (begin(io, s, mechanisms))
            (void) cont(io, s, server_first(s));
    };
}
template <typename Db>
Out
connect_and_read(Db &db, qb::pg::connection_options const &options, Seen &seen) {
    Out out;
    out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
    after_connect(db, out, seen);
    return out;
}
} // namespace auth_exchange_test

// The control: a server that completes the exchange -- it verifies the client's proof and binding -- is accepted in
// every cell it may be, bound where the link gives an end-point hash and channel_binding allows it.
TEST(AuthExchange, AServerThatProvesThePasswordIsAccepted) {
    for (const Link link : {Link::clear, Link::tls_rsa, Link::tls_ed})
        for (const cbm binding : {cbm::disable, cbm::prefer, cbm::require}) {
            if (link == Link::clear && binding == cbm::require)
                continue;
            for (char const *require_auth : {"", "scram-sha-256"}) {
                SCOPED_TRACE(std::string{link_name(link)} + " channel_binding=" + binding_name(binding) + " require_auth=" + require_auth);
                auto       seen = std::make_shared<AuthSeen>();
                AuthServer server({scram_server(mechanisms_of(link), "secret-pw", seen)}, tls_of(link));
                ASSERT_TRUE(server.listening());
                auto options            = qb::pg::connection_options::parse(server.dsn());
                options.channel_binding = binding;
                options.require_auth    = require_auth;
                options.connect_timeout = 3s;
                bool connected = false, scram = false, bound = false;
                if (link == Link::clear) {
                    qb::pg::tcp::database db;
                    connected = qb::io::async::run_sync(db.connect(options));
                    scram     = db.scram_authenticated();
                    bound     = db.used_channel_binding();
                    db.disconnect();
                } else {
                    qb::pg::tcp::ssl::database db;
                    connected = qb::io::async::run_sync(db.connect(options));
                    scram     = db.scram_authenticated();
                    bound     = db.used_channel_binding();
                    db.disconnect();
                }
                (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
                server.join();
                const bool up = !(link == Link::tls_ed && binding != cbm::disable); // no end-point hash: -PLUS refused
                EXPECT_EQ(connected, up);
                EXPECT_EQ(scram, up);
                EXPECT_EQ(bound, up && link == Link::tls_rsa && binding != cbm::disable);
                if (up) {
                    EXPECT_TRUE(seen->proof_verified) << "the server could not verify the client's proof";
                    EXPECT_TRUE(seen->binding_verified) << "the server could not verify the client's binding";
                    EXPECT_TRUE(seen->gs2_verified) << "the client's gs2 header contradicts the mechanism it chose";
                    EXPECT_TRUE(seen->nonce_verified) << "the client-final's nonce is not the one the server sent";
                }
            }
        }
}

// The suite's verifying server holds its side: a client that does not know the password -- its proof made with another
// one -- is refused (28P01, as PostgreSQL refuses it), on a cleartext link and with SCRAM-SHA-256-PLUS, and the server
// never signs: the client reads the server's refusal, nothing authenticated.
TEST(AuthExchange, TheVerifyingServerRefusesAProofOfAnotherPassword) {
    for (const Link link : {Link::clear, Link::tls_rsa}) {
        SCOPED_TRACE(link_name(link));
        auto       seen = std::make_shared<AuthSeen>();
        AuthServer server({scram_server(mechanisms_of(link), "secret-pw", seen)}, tls_of(link));
        ASSERT_TRUE(server.listening());
        auto options            = qb::pg::connection_options::parse(server.dsn());
        options.password        = "not-the-password";
        options.connect_timeout = 3s;
        bool        connected = true, scram = true;
        std::string error;
        if (link == Link::clear) {
            qb::pg::tcp::database db;
            connected = qb::io::async::run_sync(db.connect(options));
            scram     = db.scram_authenticated();
            error     = db.error().what();
            db.disconnect();
        } else {
            qb::pg::tcp::ssl::database db;
            connected = qb::io::async::run_sync(db.connect(options));
            scram     = db.scram_authenticated();
            error     = db.error().what();
            db.disconnect();
        }
        (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
        server.join();
        EXPECT_TRUE(seen->final_message) << "the premise: the client's proof reached the server";
        EXPECT_FALSE(seen->proof_verified);
        EXPECT_FALSE(connected);
        EXPECT_FALSE(scram);
        EXPECT_NE(error.find("password authentication failed"), std::string::npos) << error;
    }
}

// What the two observers say once the session they describe is LOST, then after disconnect(), then after
// prepare_reconnect(): no link, nothing authenticated, nothing bound.
TEST(AuthExchange, TheObserversReadFalseOnceTheLinkIsGone) {
    auto       seen = std::make_shared<AuthSeen>();
    AuthServer server({scram_server(kBoth, "secret-pw", seen, true)}, server_tls(EndPointHash::computable));
    ASSERT_TRUE(server.listening());
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.connect_timeout = 3s;
    qb::pg::tcp::ssl::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    ASSERT_TRUE(db.scram_authenticated() && db.used_channel_binding()) << "the premise: a session that proved the password, bound";
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s));
    EXPECT_FALSE(db.scram_authenticated()) << "the link is lost";
    EXPECT_FALSE(db.used_channel_binding());
    db.disconnect();
    EXPECT_FALSE(db.scram_authenticated()) << "after disconnect()";
    EXPECT_FALSE(db.used_channel_binding());
    db.prepare_reconnect();
    EXPECT_FALSE(db.scram_authenticated()) << "after prepare_reconnect()";
    EXPECT_FALSE(db.used_channel_binding());
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
}

// During a reconnection run -- in on_disconnected, while the next attempt makes its transport, once that attempt is
// refused -- the observers read false: no link is the one a proof was made on.
TEST(AuthExchange, TheObserversReadFalseDuringAReconnectionRun) {
    auto       real = std::make_shared<AuthSeen>();
    Seen       two;
    AuthServer server({scram_server(kBoth, "secret-pw", real, true), impostor(two, unproven_after_first(), kBoth)},
                      server_tls(EndPointHash::computable), {qb::duration::zero(), 700ms});
    ASSERT_TRUE(server.listening());
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.channel_binding = cbm::require;
    options.require_auth    = "scram-sha-256";
    options.connect_timeout = 5s;
    qb::pg::tcp::ssl::database db;
    int                        losses        = 0;
    bool                       scram_in_hook = true, bound_in_hook = true;
    db.on_disconnected([&](qb::io::down_reason) {
        ++losses;
        scram_in_hook = db.scram_authenticated();
        bound_in_hook = db.used_channel_binding();
    });
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(50ms).with_jitter(false).with_connect_timeout(5s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    ASSERT_TRUE(db.scram_authenticated() && db.used_channel_binding()) << "the premise: a session that proved the password, bound";
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::reconnecting; }, 5s));
    qb::pg::test::pump_for(300ms); // the run's attempt is making its transport: the server holds its answer
    const auto state_mid = db.state();
    const bool scram_mid = db.scram_authenticated(), bound_mid = db.used_channel_binding();
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 8s));
    const bool scram_end = db.scram_authenticated(), bound_end = db.used_channel_binding();
    db.disable_auto_reconnect();
    db.disconnect();
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
    EXPECT_EQ(losses, 1);
    EXPECT_FALSE(scram_in_hook) << "in on_disconnected";
    EXPECT_FALSE(bound_in_hook) << "in on_disconnected";
    EXPECT_EQ(state_mid, qb::io::connection_state::reconnecting) << "the premise: the run's attempt in progress";
    EXPECT_FALSE(scram_mid) << "while the run makes its next attempt";
    EXPECT_FALSE(bound_mid) << "while the run makes its next attempt";
    EXPECT_FALSE(scram_end);
    EXPECT_FALSE(bound_end);
    EXPECT_FALSE(two.query) << "a query left for the server of the run's attempt";
}

// An exchange finishes on the link it began on: its server-first and its final message, sent again on the next link of
// the same database -- alone, after this link's client-first, with this link's nonce and the first link's salt -- are
// refused.
TEST(AuthExchange, AnExchangeFinishesOnItsOwnLinkOnly) {
    for (const int variant : {0, 1, 2}) {
        SCOPED_TRACE(variant);
        auto record = std::make_shared<ScramRecord>();
        auto real   = std::make_shared<AuthSeen>();
        Seen two;
        Play again = [record, variant](AuthIo &io, Seen &s, auto const &mechanisms) {
            if (variant == 0) {
                (void) io.send(in_one_send(
                    {auth_request(11, bytes_of(record->server_first)), auth_request(12, bytes_of(record->final_message)), ok_ready()}));
            } else if (variant == 1) {
                if (begin(io, s, mechanisms)) {
                    (void) cont(io, s, record->server_first);
                    (void) io.send(in_one_send({auth_request(12, bytes_of(record->final_message)), ok_ready()}));
                }
            } else if (begin(io, s, mechanisms) && cont(io, s, server_first(s))) {
                (void) io.send(in_one_send({auth_request(12, bytes_of(record->final_message)), ok_ready()}));
            }
            hold(io, s);
        };
        AuthServer server({scram_server(kBoth, "secret-pw", real, true, false, record), impostor(two, again, kBoth)},
                          server_tls(EndPointHash::computable));
        ASSERT_TRUE(server.listening());
        auto options            = qb::pg::connection_options::parse(server.dsn());
        options.channel_binding = cbm::require;
        options.require_auth    = "scram-sha-256";
        options.connect_timeout = 3s;
        qb::pg::tcp::ssl::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
        ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s));
        const Out out = connect_and_read(db, options, two);
        db.disconnect();
        (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
        server.join();
        EXPECT_FALSE(out.connected) << two.all();
        EXPECT_FALSE(out.scram);
        EXPECT_FALSE(out.bound);
        EXPECT_FALSE(out.query);
    }
}

// Every way to a second link of one database: two connect(), one connect_with_retry(), an adoption by connect(dsn,
// raw_io) after a session that proved the password, connect(options, raw_io) after a link that took a proof -- the
// second link's exchange does not finish: refused, nothing authenticated, no query.
TEST(AuthExchange, ASecondLinkByEveryDoorRunsItsOwnExchange) {
    enum class Door { connect_twice, retry, adopt_after_real, adopt_options_after_proof };
    for (const Door door : {Door::connect_twice, Door::retry, Door::adopt_after_real, Door::adopt_options_after_proof}) {
        SCOPED_TRACE(static_cast<int>(door));
        Seen one, two;
        Out  out;
        if (door == Door::connect_twice || door == Door::retry) {
            AuthServer server({impostor(one, proof_then_end(), kBoth), impostor(two, unproven_after_first(), kBoth)},
                              server_tls(EndPointHash::computable));
            ASSERT_TRUE(server.listening());
            auto options            = qb::pg::connection_options::parse(server.dsn());
            options.channel_binding = cbm::require;
            options.require_auth    = "scram-sha-256";
            options.connect_timeout = 3s;
            qb::pg::tcp::ssl::database db;
            if (door == Door::connect_twice) {
                (void) qb::io::async::run_sync(db.connect(options));
                out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
            } else {
                out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect_with_retry(
                    options, qb::pg::RetryPolicy{}.with_max_attempts(3).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(3s))));
            }
            after_connect(db, out, two);
            db.disconnect();
            (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
            server.join();
            EXPECT_TRUE(one.has("client-final")) << "the premise: link 1 took a proof";
        } else {
            auto       real = std::make_shared<AuthSeen>();
            AuthServer server({door == Door::adopt_after_real ? scram_server({"SCRAM-SHA-256"}, "secret-pw", real, true)
                                                              : impostor(one, proof_then_end(), {"SCRAM-SHA-256"}),
                               impostor(two, unproven_after_first(), {"SCRAM-SHA-256"})},
                              std::nullopt);
            ASSERT_TRUE(server.listening());
            auto options            = qb::pg::connection_options::parse(server.dsn());
            options.require_auth    = "scram-sha-256";
            options.connect_timeout = 3s;
            qb::pg::tcp::database db;
            if (qb::io::async::run_sync(db.connect(options)))
                (void) qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s);
            qb::io::tcp::socket raw;
            ASSERT_EQ(raw.connect_v4("127.0.0.1", server.port()), 0);
            out.connected = door == Door::adopt_after_real
                                ? static_cast<bool>(qb::io::async::run_sync(db.connect(server.dsn(), std::move(raw))))
                                : static_cast<bool>(qb::io::async::run_sync(db.connect(options, std::move(raw))));
            after_connect(db, out, two);
            db.disconnect();
            (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
            server.join();
            if (door == Door::adopt_after_real)
                EXPECT_TRUE(real->proof_verified) << "the premise: link 1 proved the password";
            else
                EXPECT_TRUE(one.has("client-final")) << "the premise: link 1 took a proof";
        }
        EXPECT_FALSE(out.connected) << two.all() << " | " << out.error;
        EXPECT_FALSE(out.scram);
        EXPECT_FALSE(out.bound);
        EXPECT_FALSE(out.query);
    }
}

// After a session bound to certificate A, the next link meets certificate B: the binding the client sends is B's -- the
// server verifies it --, never A's.
TEST(AuthExchange, TheBindingSentIsThisLinksCertificate) {
    auto       one = std::make_shared<AuthSeen>(), two = std::make_shared<AuthSeen>();
    AuthServer a({scram_server(kBoth, "secret-pw", one, true)}, server_tls(EndPointHash::computable));
    AuthServer b({scram_server(kBoth, "secret-pw", two)}, server_tls(EndPointHash::computable_other));
    ASSERT_TRUE(a.listening() && b.listening());
    auto options            = qb::pg::connection_options::parse(a.dsn());
    options.channel_binding = cbm::require;
    options.connect_timeout = 3s;
    qb::pg::tcp::ssl::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s));
    auto options_b            = qb::pg::connection_options::parse(b.dsn());
    options_b.channel_binding = cbm::require;
    options_b.connect_timeout = 3s;
    const bool connected      = qb::io::async::run_sync(db.connect(options_b));
    const bool bound          = db.used_channel_binding();
    db.disconnect();
    (void) qb::pg::test::pump_until([&a, &b] { return a.ended.load() && b.ended.load(); }, 10s);
    a.join();
    b.join();
    EXPECT_TRUE(one->binding_verified) << "the premise: link 1 bound to certificate A";
    EXPECT_TRUE(connected) << db.error().what();
    EXPECT_TRUE(two->binding_verified) << "the binding sent on link 2 is not link 2's certificate hash";
    EXPECT_NE(one->cbind, two->cbind) << "the two certificates gave one binding";
    EXPECT_TRUE(bound);
}

// A database reused after an exchange that was refused (a wrong signature) meets a trust server under the defaults:
// ready, and the observers say nothing was authenticated.
TEST(AuthExchange, ADatabaseReusedAfterARefusedExchangeKeepsNothingOfIt) {
    Seen one, two;
    Play trust = [](AuthIo &io, Seen &s, auto const &) {
        (void) io.send(ok_ready());
        hold(io, s);
    };
    AuthServer server(
        {impostor(one, after_proof([](Seen &) { return "v=" + b64(std::vector<unsigned char>(32, 9)); }), kBoth), impostor(two, trust, kBoth)},
        server_tls(EndPointHash::computable));
    ASSERT_TRUE(server.listening());
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.connect_timeout = 3s;
    qb::pg::tcp::ssl::database db;
    const bool                 first       = qb::io::async::run_sync(db.connect(options));
    const bool                 scram_after = db.scram_authenticated(), bound_after = db.used_channel_binding();
    const Out                  out = connect_and_read(db, options, two);
    db.disconnect();
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
    EXPECT_FALSE(first);
    EXPECT_FALSE(scram_after);
    EXPECT_FALSE(bound_after);
    EXPECT_TRUE(out.connected) << out.error;
    EXPECT_FALSE(out.scram);
    EXPECT_FALSE(out.bound);
}

// A connect() refused before any link -- its options invalid --, after a session that proved the password was lost: the
// observers read false.
TEST(AuthExchange, TheObserversReadFalseAfterAConnectRefusedBeforeItsLink) {
    auto       seen = std::make_shared<AuthSeen>();
    AuthServer server({scram_server(kBoth, "secret-pw", seen, true)}, server_tls(EndPointHash::computable));
    ASSERT_TRUE(server.listening());
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.connect_timeout = 3s;
    qb::pg::tcp::ssl::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s));
    options.require_auth = "kerberos"; // refused at connect(), nothing sent
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(options)));
    EXPECT_FALSE(db.scram_authenticated());
    EXPECT_FALSE(db.used_channel_binding());
    db.disconnect();
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
}

// Once the exchange finished, the server sends a message out of its state -- its final message again, a second
// AuthenticationSASL, a second continuation --: refused, never let through.
TEST(AuthExchange, AMessageAfterTheExchangeFinishedIsRefused) {
    for (const int variant : {0, 1, 2}) {
        SCOPED_TRACE(variant == 0 ? "the final again" : variant == 1 ? "a second AuthenticationSASL" : "a second continuation");
        Seen        seen;
        AuthSession session = [&seen, variant](AuthIo &io) {
            if (!read_startup_io(io) || !begin(io, seen, {"SCRAM-SHA-256"}) || !cont(io, seen, server_first(seen)))
                return;
            const auto v     = auth_request(12, bytes_of(final_v(salted_password("secret-pw", kSaltRaw, 4096), auth_message(seen))));
            const auto extra = variant == 0 ? v : variant == 1 ? sasl_offer({"SCRAM-SHA-256"}) : auth_request(11, bytes_of(server_first(seen)));
            (void) io.send(in_one_send({v, extra, ok_ready()}));
            hold(io, seen);
        };
        AuthServer server({session}, std::nullopt);
        ASSERT_TRUE(server.listening());
        auto options            = qb::pg::connection_options::parse(server.dsn());
        options.connect_timeout = 3s;
        qb::pg::tcp::database db;
        const Out             out = connect_and_read(db, options, seen);
        db.disconnect();
        (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
        server.join();
        EXPECT_FALSE(out.connected) << "a message out of its state was let through: " << seen.all();
        EXPECT_FALSE(out.scram);
        EXPECT_FALSE(seen.has("p")) << "the client answered a message out of its state: " << seen.all();
    }
}

namespace auth_exchange_test {
/// One connect(options) under the defaults against a server that plays `play` after the StartupMessage: what the
/// client answered, how long connect() took, what error() says.
struct Timed {
    Out          out;
    qb::duration took{};
};
Timed
connect_once(Play play, std::vector<std::string> mechanisms = {"SCRAM-SHA-256"}, qb::duration timeout = 5s) {
    Seen       seen;
    AuthServer server({impostor(seen, std::move(play), std::move(mechanisms))}, std::nullopt);
    Timed      t;
    if (!server.listening()) {
        t.out.error = "<no server>";
        return t;
    }
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.connect_timeout = timeout;
    qb::pg::tcp::database db;
    const auto            start = qb::mono_now();
    t.out.connected             = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
    t.took                      = qb::mono_now() - start;
    after_connect(db, t.out, seen);
    db.disconnect();
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
    t.out.sent = seen.all();
    return t;
}
} // namespace auth_exchange_test

// A server-first is read as RFC 5802 writes it: `r=`, `s=`, `i=` in that order; a mandatory extension `m=` the client
// does not understand fails the exchange; the salt is base64; the count a positive decimal number with no leading zero,
// within the bound. Whatever fails it is refused before anything is computed or sent -- no proof leaves --, and the
// refusal names which rule it broke.
TEST(AuthExchange, AServerFirstThatIsNotRfc5802sIsRefusedBeforeAnyProof) {
    struct Row {
        char const                        *name;
        std::function<std::string(Seen &)> make;
        char const                        *why; ///< what the refusal names
    };
    const std::vector<Row> rows = {
        {"a mandatory extension m=", [](Seen &s) { return "m=must-understand," + server_first(s); }, "mandatory extension"},
        {"reordered", [](Seen &s) { return "s=MDEyMzQ1,r=" + nonce_in(s.client_first) + "SRV,i=4096"; }, "in that order"},
        {"i= before s=", [](Seen &s) { return "r=" + nonce_in(s.client_first) + "SRV,i=4096,s=MDEyMzQ1"; }, "in that order"},
        {"in upper case", [](Seen &s) { return "R=" + nonce_in(s.client_first) + "SRV,S=MDEyMzQ1,I=4096"; }, "in that order"},
        {"no s=", [](Seen &s) { return "r=" + nonce_in(s.client_first) + "SRV,i=4096"; }, "in that order"},
        {"s= empty", [](Seen &s) { return server_first(s, ""); }, "not base64"},
        {"s= not base64", [](Seen &s) { return server_first(s, "!!!!"); }, "not base64"},
        {"s= of a length no base64 has", [](Seen &s) { return server_first(s, "MDEyMzQ"); }, "not base64"},
        {"s= padded inside", [](Seen &s) { return server_first(s, "MD=yMzQ1"); }, "not base64"},
        {"no i=", [](Seen &s) { return "r=" + nonce_in(s.client_first) + "SRV,s=MDEyMzQ1"; }, "in that order"},
        {"i= with a leading zero", [](Seen &s) { return server_first(s, "MDEyMzQ1", "04096"); }, "iteration count"},
        {"i=0", [](Seen &s) { return server_first(s, "MDEyMzQ1", "0"); }, "iteration count"},
        {"i=+5", [](Seen &s) { return server_first(s, "MDEyMzQ1", "+5"); }, "iteration count"},
        {"i= past the bound", [](Seen &s) { return server_first(s, "MDEyMzQ1", "1000001"); }, "iteration count"},
        {"e= instead of a server-first", [](Seen &) { return std::string{"e=other-error"}; }, "in that order"},
    };
    for (auto const &row : rows) {
        SCOPED_TRACE(row.name);
        const auto t = connect_once(with_first(row.make));
        EXPECT_FALSE(t.out.connected);
        EXPECT_EQ(t.out.sent.find("PROOF"), std::string::npos) << "a proof left for a server-first that is not RFC 5802's: " << t.out.sent;
        EXPECT_NE(t.out.error.find(row.why), std::string::npos) << t.out.error;
    }
    // The control: the same server-first, well formed, gets its proof.
    const auto control = connect_once(with_first([](Seen &s) { return server_first(s); }));
    EXPECT_NE(control.out.sent.find("PROOF"), std::string::npos) << control.out.sent;
}

// The AuthMessage is made of the server-first AS RECEIVED: a server that sends an extension after `i=` -- RFC 5802 lets
// it -- and verifies the client's proof over the message it sent accepts the client, which then verifies its signature.
TEST(AuthExchange, TheAuthMessageIsTheServerFirstAsReceived) {
    for (char const *tail : {"", ",x=an-extension", ",x=a,y=b"}) {
        SCOPED_TRACE(tail);
        auto       seen = std::make_shared<AuthSeen>();
        AuthServer server({scram_server({"SCRAM-SHA-256"}, "secret-pw", seen, false, false, nullptr, tail)}, std::nullopt);
        ASSERT_TRUE(server.listening());
        auto options            = qb::pg::connection_options::parse(server.dsn());
        options.connect_timeout = 3s;
        qb::pg::tcp::database db;
        const bool            connected = qb::io::async::run_sync(db.connect(options));
        EXPECT_TRUE(connected) << db.error().what();
        EXPECT_TRUE(seen->proof_verified) << "the server could not verify a proof made over another server-first";
        EXPECT_TRUE(db.scram_authenticated());
        db.disconnect();
        (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
        server.join();
    }
}

// A final message that carries `e=` is the server's refusal: refused, with the server's own value in the text.
TEST(AuthExchange, AFinalMessageThatCarriesAnErrorIsRefusedWithTheServersWord) {
    const auto t = connect_once(after_proof([](Seen &) { return std::string{"e=invalid-proof"}; }));
    EXPECT_FALSE(t.out.connected);
    EXPECT_FALSE(t.out.scram);
    EXPECT_NE(t.out.error.find("invalid-proof"), std::string::npos) << t.out.error;
}

// Once AuthenticationOk is accepted, no authentication request is answered: a cleartext, an MD5 or a SASL request after
// it is refused, nothing is sent for it, and the startup ends there.
TEST(AuthExchange, NoAuthenticationRequestIsAnsweredAfterAuthenticationOk) {
    for (const std::uint32_t code : {3u, 5u, 10u}) {
        SCOPED_TRACE(code);
        const auto t = connect_once([code](AuthIo &io, Seen &s, auto const &) {
            const auto request =
                code == 10 ? sasl_offer({"SCRAM-SHA-256"}) : auth_request(code, code == 5 ? bytes_of("salt") : std::vector<std::uint8_t>{});
            (void) io.send(in_one_send({auth_ok_msg(), request}));
            if (const auto m = read_message(io); m && m->tag == 'p')
                s.note("AN ANSWER after AuthenticationOk");
            (void) io.send(ready_msg());
            hold(io, s);
        });
        EXPECT_FALSE(t.out.connected);
        EXPECT_EQ(t.out.sent.find("AN ANSWER"), std::string::npos) << t.out.sent;
        EXPECT_NE(t.out.error.find("after AuthenticationOk"), std::string::npos) << t.out.error;
    }
}

// A ReadyForQuery with no AuthenticationOk before it is refused when it arrives, not waited on to the attempt's
// deadline: alone, after ParameterStatus and BackendKeyData, in the middle of a SASL exchange.
TEST(AuthExchange, AReadyForQueryBeforeAuthenticationOkIsRefusedAtOnce) {
    const std::vector<std::pair<char const *, Play>> rows = {
        {"alone",
         [](AuthIo &io, Seen &s, auto const &) {
             (void) io.send(ready_msg());
             hold(io, s);
         }},
        {"after ParameterStatus and BackendKeyData",
         [](AuthIo &io, Seen &s, auto const &) {
             std::vector<std::uint8_t> key;
             put_i32(key, 7);
             put_i32(key, 9);
             (void) io.send(in_one_send({backend_msg('S', {'a', 0, 'b', 0}), backend_msg('K', key), ready_msg()}));
             hold(io, s);
         }},
        {"after the client-first", [](AuthIo &io, Seen &s, auto const &mechanisms) {
             if (begin(io, s, mechanisms))
                 (void) io.send(ready_msg());
             hold(io, s);
         }},
    };
    for (auto const &[row, play] : rows) {
        SCOPED_TRACE(row);
        const auto t = connect_once(play, {"SCRAM-SHA-256"}, 10s);
        EXPECT_FALSE(t.out.connected);
        EXPECT_LT(t.took, 3s) << "waited towards the deadline (10 s) for an AuthenticationOk";
        EXPECT_NE(t.out.error.find("before AuthenticationOk"), std::string::npos) << t.out.error;
    }
}

// NegotiateProtocolVersion: with no protocol option (`_pq_.`) in this client's StartupMessage a server has nothing to
// negotiate -- one that sends it is refused, as libpq refuses it.
TEST(AuthExchange, ANegotiateProtocolVersionThisClientDidNotAskForIsRefused) {
    const auto t = connect_once([](AuthIo &io, Seen &s, auto const &) {
        std::vector<std::uint8_t> v;
        put_i32(v, 196608);
        put_i32(v, 0);
        (void) io.send(in_one_send({backend_msg('v', v), ok_ready()}));
        hold(io, s);
    });
    EXPECT_FALSE(t.out.connected);
    EXPECT_NE(t.out.error.find("NegotiateProtocolVersion"), std::string::npos) << t.out.error;
}

namespace auth_exchange_test {
/// A link of a server that answers the StartupMessage with `bytes`, then holds the link.
AuthSession
answering(std::vector<std::uint8_t> bytes) {
    return [bytes = std::move(bytes)](AuthIo &io) {
        if (read_startup_io(io) && io.send(bytes))
            io.until_closed();
    };
}
/// A link of a ready trust session the server keeps until the client closes it.
AuthSession
trust_ready() {
    return answering(ok_ready());
}
/// A FATAL of the server, with its SQLSTATE.
std::vector<std::uint8_t>
fatal_of(std::string const &code) {
    return error_or_notice('E', "FATAL", code, "refused (" + code + ")");
}
struct RunEnd {
    bool        ready = false;
    int         links = 0;
    std::string error;
};
/// connect_with_retry(): two attempts 20 ms apart, the first link `first`, the second a ready trust session.
/// A handshake hook that refuses the session.
qb::io::async::task<bool>
refusing_hook(qb::pg::handshake_session &) {
    co_return false;
}
RunEnd
run_against(AuthSession first, bool hook_refuses, std::function<void(qb::pg::connection_options &)> set = {}) {
    AuthServer server({std::move(first), trust_ready()}, std::nullopt);
    RunEnd     out;
    if (!server.listening())
        return out;
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.connect_timeout = 3s;
    if (set)
        set(options);
    qb::pg::tcp::database db;
    if (hook_refuses)
        db.set_handshake([](qb::pg::handshake_session &hs) { return refusing_hook(hs); });
    out.ready = static_cast<bool>(
        qb::io::async::run_sync(db.connect_with_retry(options, qb::pg::RetryPolicy{}.with_max_attempts(2).with_initial_delay(20ms))));
    out.error = db.error().what();
    db.disconnect();
    qb::pg::test::pump_for(50ms);
    out.links = server.accepted.load();
    for (int left = 2 - out.links; left > 0; --left) { // a run that ended left a session waiting: a link that closes at once
        qb::io::tcp::socket poke;
        (void) poke.connect_v4("127.0.0.1", server.port());
        qb::pg::test::pump_for(20ms);
    }
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
    return out;
}
/// One connect() against a server whose one link is `first`: the client's error -- why that attempt failed.
std::string
attempt_once(AuthSession first, bool hook_refuses, std::function<void(qb::pg::connection_options &)> set = {},
             std::function<void(qb::pg::tcp::database &)> prepare = {}) {
    AuthServer server({std::move(first)}, std::nullopt);
    if (!server.listening())
        return "<no server>";
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.connect_timeout = 3s;
    if (set)
        set(options);
    qb::pg::tcp::database db;
    if (prepare)
        prepare(db);
    if (hook_refuses)
        db.set_handshake([](qb::pg::handshake_session &hs) { return refusing_hook(hs); });
    const bool        up  = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
    const std::string why = up ? std::string{"<ready>"} : std::string{db.error().what()};
    if (why.find("a protocol violation") != std::string::npos || why.find(" octets before AuthenticationOk: too long") != std::string::npos) {
        EXPECT_EQ(db.down_reason(), qb::io::down_reason::protocol) << why; // Huly QB-1444
    }
    db.disconnect();
    qb::pg::test::pump_for(50ms);
    if (server.accepted.load() == 0) { // the options refused before any link: a link that closes at once
        qb::io::tcp::socket poke;
        (void) poke.connect_v4("127.0.0.1", server.port());
        qb::pg::test::pump_for(20ms);
    }
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
    return why;
}
} // namespace auth_exchange_test

namespace auth_exchange_test {
/// A link whose server sends `first` (a password request), reads the client's answer, then sends `second`, and counts
/// every message the client sends after that answer.
AuthSession
two_requests(std::vector<std::uint8_t> first, std::vector<std::uint8_t> second, std::shared_ptr<int> after) {
    return [first = std::move(first), second = std::move(second), after](AuthIo &io) {
        if (!read_startup_io(io) || !io.send(first))
            return;
        const auto answer = read_message(io);
        if (!answer || answer->tag != 'p' || !io.send(second))
            return;
        while (auto m = read_message(io))
            if (m->tag != 'X')
                ++*after;
    };
}
/// A link that completes an exchange for the suite's password -- its final message verifies -- then sends a second final.
Play
verified_final_twice() {
    return [](AuthIo &io, Seen &s, auto const &m) {
        if (begin(io, s, m) && cont(io, s, server_first(s))) {
            const auto v = final_v(salted_password("secret-pw", kSaltRaw, 4096), auth_message(s));
            (void) io.send(in_one_send({auth_request(12, bytes_of(v)), auth_request(12, bytes_of(v))}));
        }
        hold(io, s);
    };
}
} // namespace auth_exchange_test

// A reconnection run ends on a verdict of authentication, from any of its three parties: the server's on this
// connection (its credentials or its database refused: 28xxx, 3D000); this connection's on the server (its link did
// not finish the exchange the options require -- a signature that does not verify, a final message before this
// link's proof, an exchange skipped -- or, by what it offers, cannot); the application's (its handshake hook refused).
// Everything below or beside authentication fails the attempt and the run's policy decides: the link lost, a server
// that is busy (53300, 57P03), a message the protocol does not allow at that point (Huly QB-1286).
TEST(AuthExchange, ARunEndsOnAVerdictOfAuthenticationAndNowhereElse) {
    Seen seen;
    struct Row {
        char const                                       *what;
        AuthSession                                       first;
        std::function<void(qb::pg::connection_options &)> set;
        bool                                              ends;
        bool                                              hook_refuses = false;
        int                                               links        = -1; ///< -1: 1 where the run ends, 2 where it goes on
    };
    std::vector<std::uint8_t> v;
    put_i32(v, 196608);
    put_i32(v, 0);
    const std::vector<Row> rows = {
        {"FATAL 28P01: the credentials refused", answering(fatal_of("28P01")), {}, true},
        {"FATAL 3D000: the database refused", answering(fatal_of("3D000")), {}, true},
        {"a signature that does not verify", impostor(seen, after_proof([](Seen &) { return unproven_final(); }), {"SCRAM-SHA-256"}), {}, true},
        {"a final message before this link's proof",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(auth_request(12, bytes_of(unproven_final())));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         true},
        {"a second AuthenticationSASL during the exchange",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(sasl_offer(m));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         false},
        {"an AuthenticationSASLContinue with no client-first of this link",
         answering(auth_request(11, bytes_of("r=abcSRVNONCE,s=MDEyMzQ1Njc4OWFiY2RlZg==,i=4096"))),
         {},
         false},
        {"a server-first whose nonce does not extend the client's",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(auth_request(11, bytes_of("r=ANOTHERNONCEanothernonce,s=MDEyMzQ1Njc4OWFiY2RlZg==,i=4096")));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         false},
        {"a server-first with a mandatory extension m=",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(auth_request(11, bytes_of("m=x," + server_first(s))));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         false},
        {"a server-first whose iteration count is 1, the proof taken, then the link held",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) cont(io, s, server_first(s, "MDEyMzQ1Njc4OWFiY2RlZg==", "1"));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         false},
        {"a cleartext request once this link's client-first has left",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(auth_request(3, {}));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         false},
        {"an MD5 request once this link's client-first has left",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(auth_request(5, bytes_of("salt")));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         false},
        {"an AuthenticationSASL that names no mechanism", answering(sasl_offer({})), {}, false},
        {"a final message that is the server's error (e=)",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m) && cont(io, s, server_first(s)))
                          (void) io.send(auth_request(12, bytes_of("e=other-error")));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         true},
        {"a method this client cannot do (GSSAPI)", answering(auth_request(7, {})), {}, true},
        {"AuthenticationOk cut into the exchange",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(in_one_send({auth_ok_msg(), ready_msg()}));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         {},
         true},
        {"require_auth=scram-sha-256: a cleartext request first", answering(auth_request(3, {})),
         [](qb::pg::connection_options &o) { o.require_auth = "scram-sha-256"; }, true},
        {"require_auth=scram-sha-256: a cleartext request once this link's client-first has left",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(auth_request(3, {}));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         [](qb::pg::connection_options &o) { o.require_auth = "scram-sha-256"; }, true},
        {"a second final message after one that verified", impostor(seen, verified_final_twice(), {"SCRAM-SHA-256"}), {}, false},
        {"require_auth=password: a cleartext request, answered, then an AuthenticationSASL",
         two_requests(auth_request(3, {}), sasl_offer({"SCRAM-SHA-256"}), std::make_shared<int>(0)),
         [](qb::pg::connection_options &o) { o.require_auth = "password"; }, true},
        {"require_auth=scram-sha-256: a second AuthenticationSASL naming OAUTHBEARER once the client-first has left",
         impostor(seen,
                  [](AuthIo &io, Seen &s, auto const &m) {
                      if (begin(io, s, m))
                          (void) io.send(sasl_offer({"OAUTHBEARER"}));
                      hold(io, s);
                  },
                  {"SCRAM-SHA-256"}),
         [](qb::pg::connection_options &o) { o.require_auth = "scram-sha-256"; }, true},
        {"an MD5 request, answered, then a cleartext one",
         two_requests(auth_request(5, bytes_of("salt")), auth_request(3, {}), std::make_shared<int>(0)),
         {},
         false},
        {"a cleartext request, answered, then an MD5 one",
         two_requests(auth_request(3, {}), auth_request(5, bytes_of("salt")), std::make_shared<int>(0)),
         {},
         false},
        {"a cleartext request, answered, then an AuthenticationSASL",
         two_requests(auth_request(3, {}), sasl_offer({"SCRAM-SHA-256"}), std::make_shared<int>(0)),
         {},
         false},
        {"an MD5 request, answered, then an AuthenticationSASL",
         two_requests(auth_request(5, bytes_of("salt")), sasl_offer({"SCRAM-SHA-256"}), std::make_shared<int>(0)),
         {},
         false},
        {"SCRAM, and no password configured",
         impostor(seen,
                  [](AuthIo &io, Seen &st, auto const &m) {
                      (void) begin(io, st, m);
                      hold(io, st);
                  },
                  {"SCRAM-SHA-256"}),
         [](qb::pg::connection_options &o) { o.password.clear(); }, true},
        {"an authentication request cut short", answering(backend_msg('R', {0, 0})), {}, false},
        {"an AuthenticationMD5Password cut short", answering(auth_request(5, bytes_of("sa"))), {}, false},
        {"an authentication request of 2001 octets, its header alone", answering({'R', 0, 0, 0x07, 0xd1}), {}, false},
        {"an exchange the options require, skipped", answering(ok_ready()),
         [](qb::pg::connection_options &o) { o.require_auth = "scram-sha-256"; }, true},
        {"SCRAM-SHA-256-PLUS alone on a cleartext link: the link's refusal, channel_binding=disable not reached",
         impostor(seen,
                  [](AuthIo &io, Seen &st, auto const &m) {
                      (void) begin(io, st, m);
                      hold(io, st);
                  },
                  {"SCRAM-SHA-256-PLUS"}),
         [](qb::pg::connection_options &o) { o.channel_binding = cbm::disable; }, true},
        {"channel_binding=require on a cleartext link",
         impostor(seen,
                  [](AuthIo &io, Seen &st, auto const &m) {
                      (void) begin(io, st, m);
                      hold(io, st);
                  },
                  {"SCRAM-SHA-256"}),
         [](qb::pg::connection_options &o) { o.channel_binding = cbm::require; }, true, false, 0}, // refused before any link
        {"require_auth=scram-sha-256 against an md5 request", answering(auth_request(5, bytes_of("salt"))),
         [](qb::pg::connection_options &o) { o.require_auth = "scram-sha-256"; }, true},
        {"the handshake hook refused the session", trust_ready(), {}, true, true},
        {"a link lost during the start-up", [](AuthIo &io) { (void) read_startup_io(io); }, {}, false},
        {"FATAL 53300: busy", answering(fatal_of("53300")), {}, false},
        {"FATAL 57P03: starting up", answering(fatal_of("57P03")), {}, false},
        {"a ReadyForQuery before AuthenticationOk", answering(ready_msg()), {}, false},
        {"an authentication request after AuthenticationOk", answering(in_one_send({auth_ok_msg(), auth_request(3, {})})), {}, false},
        {"an unasked NegotiateProtocolVersion", answering(backend_msg('v', v)), {}, false},
        {"a CommandComplete before AuthenticationOk", answering(backend_msg('C', bytes_of("BEGIN"))), {}, false},
        {"a CommandComplete between AuthenticationOk and the first ReadyForQuery",
         answering(in_one_send({auth_ok_msg(), backend_msg('C', bytes_of("BEGIN"))})),
         {},
         false},
    };
    // Why each row's first attempt failed, in the client's words: where the run ends, its error; where it goes on,
    // the error of one connect() against the same first link -- so that a client that only waited out its deadline
    // does not pass a row that says the server broke the protocol.
    const std::map<std::string, std::string> cause = {
        {"FATAL 28P01: the credentials refused", "refused (28P01)"},
        {"FATAL 3D000: the database refused", "refused (3D000)"},
        {"a signature that does not verify", "SCRAM-SHA-256 server signature: server signature does not match. Authentication failed"},
        {"a final message before this link's proof",
         "AuthenticationSASLFinal before this link's SCRAM proof (the client-first sent, the server-first awaited): refused"},
        {"a second AuthenticationSASL during the exchange", "a second AuthenticationSASL on this link (duplicate SASL authentication request; "
                                                            "the client-first sent, the server-first awaited): a protocol violation"},
        {"an AuthenticationSASLContinue with no client-first of this link",
         "AuthenticationSASLContinue with no SCRAM client-first of this link waiting for it (no SASL exchange began on this link): a protocol "
         "violation"},
        {"a server-first whose nonce does not extend the client's",
         "the client could not answer the server's authentication: SCRAM: server nonce does not extend the client nonce"},
        {"a server-first with a mandatory extension m=", "the client could not answer the server's authentication: SCRAM: the server-first "
                                                         "message carries a mandatory extension (m=) this client does not understand"},
        {"a server-first whose iteration count is 1, the proof taken, then the link held", "connection timeout"},
        {"a cleartext request once this link's client-first has left",
         "an AuthenticationCleartextPassword (code 3) during this link's SCRAM exchange (the client-first sent, the server-first awaited): a "
         "protocol violation"},
        {"an MD5 request once this link's client-first has left", "an AuthenticationMD5Password (code 5) during this link's SCRAM exchange "
                                                                  "(the client-first sent, the server-first awaited): a protocol violation"},
        {"an AuthenticationSASL that names no mechanism", "an AuthenticationSASL that names no mechanism: a protocol violation"},
        {"a final message that is the server's error (e=)",
         "SCRAM-SHA-256 server signature: the server's final message is an error: other-error"},
        {"a method this client cannot do (GSSAPI)", "the server asks for GSSAPI authentication (code 7), which this client does not implement"},
        {"AuthenticationOk cut into the exchange", "AuthenticationOk without a verified SCRAM server signature"},
        {"require_auth=scram-sha-256: a cleartext request first",
         "require_auth=scram-sha-256: the server asked for password (cleartext) authentication, which it does not allow"},
        {"require_auth=scram-sha-256: a cleartext request once this link's client-first has left",
         "require_auth=scram-sha-256: the server asked for password (cleartext) authentication, which it does not allow"},
        {"a second final message after one that verified",
         "a second AuthenticationSASLFinal after this link's exchange finished (its signature verified): a protocol violation"},
        {"an MD5 request, answered, then a cleartext one",
         "an authentication request (code 3) after this link answered a password request: a protocol violation"},
        {"a cleartext request, answered, then an MD5 one",
         "an authentication request (code 5) after this link answered a password request: a protocol violation"},
        {"a cleartext request, answered, then an AuthenticationSASL",
         "an authentication request (code 10) after this link answered a password request: a protocol violation"},
        {"an MD5 request, answered, then an AuthenticationSASL",
         "an authentication request (code 10) after this link answered a password request: a protocol violation"},
        {"SCRAM, and no password configured", "the server asks for SCRAM-SHA-256 authentication, and no password is configured"},
        {"an authentication request cut short", "an authentication request cut short, its code missing: a protocol violation"},
        {"an AuthenticationMD5Password cut short", "an AuthenticationMD5Password cut short, its salt missing: a protocol violation"},
        {"an authentication request of 2001 octets, its header alone",
         "an Authentication of 2001 octets before AuthenticationOk: too long, 2000 at most"},
        {"an exchange the options require, skipped",
         "require_auth=scram-sha-256: the server authenticated the client without asking for any method (none), which it does not allow"},
        {"require_auth=password: a cleartext request, answered, then an AuthenticationSASL",
         "require_auth=password: the server asked for scram-sha-256 (SASL) authentication, which it does not allow"},
        {"require_auth=scram-sha-256: a second AuthenticationSASL naming OAUTHBEARER once the client-first has left",
         "require_auth=scram-sha-256: the server asked for oauth (SASL OAUTHBEARER) authentication, which it does not allow"},
        {"SCRAM-SHA-256-PLUS alone on a cleartext link: the link's refusal, channel_binding=disable not reached",
         "the server offers SCRAM-SHA-256-PLUS on a connection that is not TLS: refused, whatever else it offers (a proxy may have stripped "
         "the encryption)"},
        {"channel_binding=require on a cleartext link",
         "channel_binding=require, and this connection is not TLS: channel binding needs a TLS link"},
        {"require_auth=scram-sha-256 against an md5 request",
         "require_auth=scram-sha-256: the server asked for md5 authentication, which it does not allow"},
        {"the handshake hook refused the session", "the handshake hook refused the connection"},
        {"a link lost during the start-up", "database disconnected"},
        {"FATAL 53300: busy", "refused (53300)"},
        {"FATAL 57P03: starting up", "refused (57P03)"},
        {"a ReadyForQuery before AuthenticationOk", "a ReadyForQuery before AuthenticationOk: a protocol violation"},
        {"an authentication request after AuthenticationOk", "an authentication request after AuthenticationOk: a protocol violation"},
        {"an unasked NegotiateProtocolVersion",
         "a NegotiateProtocolVersion, but this client asked for protocol 3.0 and no protocol option: a protocol violation"},
        {"a CommandComplete before AuthenticationOk", "a CommandComplete before AuthenticationOk: a protocol violation"},
        {"a CommandComplete between AuthenticationOk and the first ReadyForQuery",
         "a CommandComplete between AuthenticationOk and the first ReadyForQuery: a protocol violation"},
    };
    for (auto const &row : rows) {
        SCOPED_TRACE(row.what);
        const auto r = run_against(row.first, row.hook_refuses, row.set);
        if (row.ends)
            EXPECT_FALSE(r.ready) << "the run made its next attempt";
        else
            EXPECT_TRUE(r.ready) << "the run ended: " << r.error;
        EXPECT_EQ(r.links, row.links >= 0 ? row.links : row.ends ? 1 : 2) << r.error;
        const auto it = cause.find(row.what);
        ASSERT_NE(it, cause.end()) << "a row with no cause";
        const std::string why = row.ends ? r.error : attempt_once(row.first, row.hook_refuses, row.set);
        EXPECT_EQ(why, it->second) << "the full cause";
    }
}

// Once this link's client-first has left, a cleartext or an MD5 request is a message the protocol does not allow
// there: the attempt fails and nothing is answered (Huly QB-1286).
TEST(AuthExchange, ARequestOtherThanTheExchangesOwnIsAnsweredWithNothing) {
    for (const int code : {3, 5}) {
        SCOPED_TRACE(code == 3 ? "AuthenticationCleartextPassword" : "AuthenticationMD5Password");
        Seen       seen;
        const auto why = attempt_once(impostor(seen,
                                               [code](AuthIo &io, Seen &s, auto const &m) {
                                                   if (begin(io, s, m))
                                                       (void) io.send(code == 3 ? auth_request(3, {}) : auth_request(5, bytes_of("salt")));
                                                   hold(io, s);
                                               },
                                               {"SCRAM-SHA-256"}),
                                      false);
        EXPECT_NE(why.find("during this link's SCRAM exchange"), std::string::npos) << why;
        EXPECT_NE(why.find("a protocol violation"), std::string::npos) << why;
        EXPECT_EQ(seen.all().find(" ; p"), std::string::npos) << "the client answered: " << seen.all();
    }
}

namespace auth_exchange_test {
/// connect() run as a coroutine of its own, so that the test can end its link while the handshake is in progress.
qb::io::async::task<void>
connect_into(qb::pg::tcp::ssl::database &db, qb::pg::connection_options options, bool &connected, bool &done) {
    connected = co_await db.connect(options);
    done      = true;
}
} // namespace auth_exchange_test

namespace auth_exchange_test {
/// A link of a server that takes the client's proof, then holds the link without a word: the client's handshake waits.
AuthSession
proof_then_hold(std::vector<std::string> mechanisms, std::shared_ptr<AuthSeen> seen) {
    return [mechanisms = std::move(mechanisms), seen](AuthIo &io) {
        if (!read_startup_io(io) || !io.send(sasl_offer(mechanisms)))
            return;
        const auto first = read_p(io);
        if (!first)
            return;
        seen->first_message = true;
        const auto nonce    = nonce_of(first->substr(first->find('\0') + 5));
        if (nonce.empty() || !io.send(sasl_cont("r=" + nonce + "0123456789abcdef,s=MDEyMzQ1,i=4096")))
            return;
        if (read_p(io))
            seen->final_message = true;
        io.until_closed();
    };
}
} // namespace auth_exchange_test

// While a handshake waits -- the client's proof sent, the server's word not come -- the observers read false at every
// turn of the loop: nothing is authenticated or bound before the exchange finished (Huly QB-1286).
TEST(AuthExchange, TheObserversReadFalseWhileAHandshakeWaits) {
    auto       seen = std::make_shared<AuthSeen>();
    AuthServer server({proof_then_hold(kBoth, seen)}, server_tls(EndPointHash::computable));
    ASSERT_TRUE(server.listening());
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.channel_binding = cbm::require;
    options.connect_timeout = 1s;
    qb::pg::tcp::ssl::database db;
    bool                       connected = true, done = false;
    qb::io::async::coro_scheduler().spawn(connect_into(db, options, connected, done));
    int reads = 0, scram = 0, bound = 0;
    (void) qb::pg::test::pump_until(
        [&] {
            if (seen->final_message) {
                ++reads;
                scram += db.scram_authenticated() ? 1 : 0;
                bound += db.used_channel_binding() ? 1 : 0;
            }
            return done;
        },
        10s);
    EXPECT_TRUE(done);
    EXPECT_FALSE(connected);
    EXPECT_GT(reads, 0) << "the premise: the observers read while the handshake waited after the client's proof";
    EXPECT_EQ(scram, 0) << "read authenticated while the handshake waited";
    EXPECT_EQ(bound, 0) << "read bound while the handshake waited";
    db.disconnect();
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
}

// Inside the callbacks the client's own disconnect() runs -- the error callback of a query it fails --, and right after
// it returns, the connection is down and the observers read false: the client's end of the session ends its exchange
// before any callback runs (Huly QB-1286).
TEST(AuthExchange, TheObserversReadFalseInsideTheCallbacksOfTheClientsOwnDisconnect) {
    auto       seen = std::make_shared<AuthSeen>();
    AuthServer server({scram_server(kBoth, "secret-pw", seen)}, server_tls(EndPointHash::computable));
    ASSERT_TRUE(server.listening());
    auto options            = qb::pg::connection_options::parse(server.dsn());
    options.channel_binding = cbm::require;
    options.require_auth    = "scram-sha-256";
    options.connect_timeout = 3s;
    qb::pg::tcp::ssl::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    ASSERT_TRUE(db.scram_authenticated() && db.used_channel_binding()) << "the premise: a session that proved the password, bound";
    int  told              = 0;
    bool scram_in_callback = true, bound_in_callback = true;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        ++told;
        scram_in_callback = db.scram_authenticated();
        bound_in_callback = db.used_channel_binding();
    });
    qb::pg::test::pump_for(20ms); // the query sent: the server never answers it
    db.disconnect();
    EXPECT_FALSE(db.scram_authenticated()) << "right after disconnect()";
    EXPECT_FALSE(db.used_channel_binding());
    (void) qb::pg::test::pump_until([&told] { return told != 0; }, 5s);
    ASSERT_EQ(told, 1) << "the premise: the query's error callback ran";
    EXPECT_FALSE(scram_in_callback) << "down by the client's own disconnect(), and read authenticated in its callback";
    EXPECT_FALSE(bound_in_callback);
    (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
    server.join();
}

// Every way a link ends reaches the exchange's one owner, on(disconnected): the link lost; disconnect() of a ready
// session; disconnect() during the handshake, after AuthenticationOk; an attempt the server refuses after its exchange
// finished (FATAL after AuthenticationOk); an attempt whose deadline falls after AuthenticationOk. Right after each end
// -- no link, none being made -- the observers read false; then the next link's server runs an exchange of its own from
// its client-first, and the client proves the password and binds to that link (Huly QB-1286).
TEST(AuthExchange, EveryEndOfALinkEndsItsExchange) {
    enum class End { lost, disconnected, disconnected_in_handshake, refused_after_ok, deadline_after_ok };
    for (const End end : {End::lost, End::disconnected, End::disconnected_in_handshake, End::refused_after_ok, End::deadline_after_ok}) {
        const bool ready = end == End::lost || end == End::disconnected; // link 1 becomes a session
        SCOPED_TRACE(end == End::lost                        ? "the link lost"
                     : end == End::disconnected              ? "disconnect() of a ready session"
                     : end == End::disconnected_in_handshake ? "disconnect() during the handshake, after AuthenticationOk"
                     : end == End::refused_after_ok          ? "the attempt refused after AuthenticationOk"
                                                             : "the attempt's deadline after AuthenticationOk");
        const AfterOk after_ok = end == End::refused_after_ok ? AfterOk::refused : ready ? AfterOk::ready : AfterOk::held;
        auto          one = std::make_shared<AuthSeen>(), two = std::make_shared<AuthSeen>();
        AuthServer    server(
            {scram_server(kBoth, "secret-pw", one, end == End::lost, false, nullptr, {}, after_ok), scram_server(kBoth, "secret-pw", two)},
            server_tls(EndPointHash::computable));
        ASSERT_TRUE(server.listening());
        auto options            = qb::pg::connection_options::parse(server.dsn());
        options.channel_binding = cbm::require;
        options.require_auth    = "scram-sha-256";
        options.connect_timeout = 3s;
        auto first_options      = options;
        if (end == End::deadline_after_ok)
            first_options.connect_timeout = 1s;
        qb::pg::tcp::ssl::database db;
        bool                       first = false, first_done = false, scram_before = false, bound_before = false;
        qb::io::async::coro_scheduler().spawn(connect_into(db, first_options, first, first_done));
        if (end == End::disconnected_in_handshake) {
            EXPECT_TRUE(qb::pg::test::pump_until([&db] { return db.scram_authenticated(); }, 5s)) << "the premise: the exchange finished";
            scram_before = db.scram_authenticated();
            bound_before = db.used_channel_binding();
            EXPECT_EQ(db.state(), qb::io::connection_state::handshaking) << "the premise: no ReadyForQuery yet";
            db.disconnect();
        }
        EXPECT_TRUE(qb::pg::test::pump_until([&first_done] { return first_done; }, 5s)) << "connect() never answered";
        if (end != End::disconnected_in_handshake) {
            scram_before = db.scram_authenticated();
            bound_before = db.used_channel_binding();
        }
        if (end == End::lost)
            EXPECT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s));
        else if (end == End::disconnected)
            db.disconnect();
        const auto state_after = db.state();
        const bool scram_after = db.scram_authenticated(), bound_after = db.used_channel_binding();
        db.prepare_reconnect();
        const bool second    = qb::io::async::run_sync(db.connect(options));
        const bool scram_two = db.scram_authenticated(), bound_two = db.used_channel_binding();
        db.disconnect();
        (void) qb::pg::test::pump_until([&server] { return server.ended.load(); }, 10s);
        server.join();
        ASSERT_TRUE(one->proof_verified && one->binding_verified) << "the premise: link 1's exchange finished, bound";
        EXPECT_EQ(first, ready);
        if (ready || end == End::disconnected_in_handshake) { // read with link 1 still open
            EXPECT_TRUE(scram_before) << "the premise: link 1's exchange finished";
            EXPECT_TRUE(bound_before);
        } else { // read after connect() answered false: the link already ended
            EXPECT_FALSE(scram_before) << "connect() answered false: the observer reads the exchange of a link that ended";
            EXPECT_FALSE(bound_before);
        }
        EXPECT_EQ(state_after, qb::io::connection_state::down) << "the premise: no link, none being made";
        EXPECT_FALSE(scram_after) << "no link: the observer reads the exchange of a link that ended";
        EXPECT_FALSE(bound_after) << "no link: the observer reads the exchange of a link that ended";
        EXPECT_TRUE(second) << db.error().what();
        EXPECT_TRUE(two->first_message) << "link 2's exchange did not begin with its own client-first";
        EXPECT_TRUE(two->proof_verified && two->binding_verified) << "link 2's server verified no proof, no binding of its own";
        EXPECT_TRUE(scram_two);
        EXPECT_TRUE(bound_two);
    }
}

// Once this link has answered a password request, the server answers AuthenticationOk or an ErrorResponse (the
// protocol's own text): any other request is a message it does not allow there. The attempt fails and nothing more is
// sent (Huly QB-1286).
TEST(AuthExchange, ARequestAfterAnAnsweredPasswordRequestIsAnsweredWithNothing) {
    struct Pair {
        char const               *what;
        std::vector<std::uint8_t> first, second;
    };
    for (auto const &pair :
         {Pair{"MD5, then cleartext", auth_request(5, bytes_of("salt")), auth_request(3, {})},
          Pair{"cleartext, then MD5", auth_request(3, {}), auth_request(5, bytes_of("salt"))},
          Pair{"cleartext, then SASL", auth_request(3, {}), sasl_offer({"SCRAM-SHA-256"})},
          Pair{"MD5, then SASL", auth_request(5, bytes_of("salt")), sasl_offer({"SCRAM-SHA-256"})}}) {
        SCOPED_TRACE(pair.what);
        auto       after = std::make_shared<int>(0);
        const auto why   = attempt_once(two_requests(pair.first, pair.second, after), false);
        EXPECT_NE(why.find("after this link answered a password request: a protocol violation"), std::string::npos) << why;
        EXPECT_EQ(*after, 0) << "the client sent more after its password";
    }
}

// One request after an answered password request is legal: another cleartext one after a cleartext one. PostgreSQL's PAM
// method asks once a prompt of the stack, and libpq answers each with its password (Huly QB-1378).
TEST(AuthExchange, AFurtherCleartextRequestAfterACleartextOneIsAnswered) {
    auto       answers = std::make_shared<std::vector<std::string>>();
    const auto why     = attempt_once(
        [answers](AuthIo &io) {
            if (!read_startup_io(io))
                return;
            for (int prompt = 0; prompt < 3; ++prompt) {
                if (!io.send(auth_request(3, {})))
                    return;
                const auto answer = read_message(io);
                if (!answer || answer->tag != 'p')
                    return;
                answers->push_back(answer->body);
            }
            (void) io.send(ok_ready());
            while (read_message(io)) {
            }
        },
        false);
    EXPECT_EQ(why, "<ready>");
    ASSERT_EQ(answers->size(), 3u);
    for (auto const &answer : *answers)
        EXPECT_EQ(answer, (std::string{"secret-pw"} + '\0'));
}

// With no password configured a SCRAM exchange would prove the empty one, which every peer knows: refused before anything
// is sent, as libpq refuses it (Huly QB-1378).
TEST(AuthExchange, AScramRequestWithNoPasswordConfiguredIsAnsweredWithNothing) {
    auto       sent = std::make_shared<int>(0);
    const auto why  = attempt_once(
        [sent](AuthIo &io) {
            if (!read_startup_io(io) || !io.send(sasl_offer({"SCRAM-SHA-256"})))
                return;
            while (auto m = read_message(io))
                if (m->tag != 'X')
                    ++*sent;
        },
        false, [](qb::pg::connection_options &o) { o.password.clear(); });
    EXPECT_EQ(why, "the server asks for SCRAM-SHA-256 authentication, and no password is configured");
    EXPECT_EQ(*sent, 0);
}

// Before AuthenticationOk a message longer than libpq takes there is refused from its header: these servers send five
// octets and wait, and no body is waited for. A message at the bound is read, and so is a longer one once the server
// has authenticated the client (Huly QB-1378).
TEST(AuthExchange, AStartUpMessageOverItsBoundIsRefusedFromItsHeader) {
    const auto header_alone = [](char tag, std::uint32_t length) -> AuthSession {
        return [tag, length](AuthIo &io) {
            std::vector<std::uint8_t> header{static_cast<std::uint8_t>(tag)};
            put_i32(header, length);
            if (!read_startup_io(io) || !io.send(header))
                return;
            while (read_message(io)) {
            }
        };
    };
    struct Row {
        char          tag;
        std::uint32_t length;
        char const   *why;
    };
    for (auto const &row :
         {Row{'R', 2001, "an Authentication of 2001 octets before AuthenticationOk: too long, 2000 at most"},
          Row{'v', 2001, "a NegotiateProtocolVersion of 2001 octets before AuthenticationOk: too long, 2000 at most"},
          Row{'E', 30001, "an ErrorResponse of 30001 octets before AuthenticationOk: too long, 30000 at most"},
          Row{'D', 50000000, "a DataRow before AuthenticationOk: a protocol violation"}}) {
        SCOPED_TRACE(row.why);
        EXPECT_EQ(attempt_once(header_alone(row.tag, row.length), false), row.why);
    }
    const auto answer = [](std::vector<std::uint8_t> bytes) -> AuthSession {
        return [bytes = std::move(bytes)](AuthIo &io) {
            if (!read_startup_io(io) || !io.send(bytes))
                return;
            while (read_message(io)) {
            }
        };
    };
    // An ErrorResponse of 30000 octets exactly, its length field counted: its words are the server's, whole.
    const auto  around = error_or_notice('E', "FATAL", "53300", "").size() - 1;
    std::string words(30000 - around, 'w');
    const auto  error = error_or_notice('E', "FATAL", "53300", words);
    ASSERT_EQ(error.size(), 30001u);
    EXPECT_NE(attempt_once(answer(error), false).find(words), std::string::npos);
    // After AuthenticationOk: a ParameterStatus of 5000 octets, then the ReadyForQuery.
    EXPECT_EQ(
        attempt_once(answer(in_one_send(
                         {auth_ok_msg(), backend_msg('S', bytes_of(std::string{"note"} + '\0' + std::string(5000, 'v') + '\0')), ready_msg()})),
                     false),
        "<ready>");
}

// A server that does not know a protocol option of the StartupMessage names it in a NegotiateProtocolVersion and goes on:
// the session is ready. Any other one is refused, and the refusal says what the client asked (Huly QB-1378).
TEST(AuthExchange, ANegotiateProtocolVersionThatAnswersAnOptionOfThisClientIsAdmitted) {
    const auto negotiation = [](std::uint32_t version, std::uint32_t count, std::vector<std::string> const &names,
                                std::string const &behind = {}) {
        std::vector<std::uint8_t> v;
        put_i32(v, version);
        put_i32(v, count);
        for (auto const &name : names) {
            v.insert(v.end(), name.begin(), name.end());
            v.push_back(0);
        }
        v.insert(v.end(), behind.begin(), behind.end());
        return backend_msg('v', v);
    };
    const std::string option = std::string{"_pq_.of_this_client"} + '\0' + "on" + '\0';
    const auto        why    = [&option](std::vector<std::vector<std::uint8_t>> const &before_ok, bool with_option = true) {
        const auto sent = std::make_shared<std::string>(); // the StartupMessage's parameters: attempt_once() joins its server
        const auto said = attempt_once(
            [before_ok = before_ok, sent](AuthIo &io) {
                if (!read_startup_io(io, sent.get()))
                    return;
                for (auto const &message : before_ok)
                    if (!io.send(message))
                        return;
                (void) io.send(ok_ready());
                while (read_message(io)) {
                }
            },
            // Far from the time an exchange takes: a thread stopped between the link and the StartupMessage would end there.
            false, [](qb::pg::connection_options &options) { options.connect_timeout = 60s; },
            [with_option](qb::pg::tcp::database &db) {
                db.set_startup_option("search_path", "public");
                if (with_option)
                    db.set_startup_option("_pq_.of_this_client", "on");
            });
        EXPECT_EQ(sent->find(option) != std::string::npos, with_option) << "what the StartupMessage carries";
        return said;
    };
    const std::uint32_t v3 = 196608; // 3.0
    EXPECT_EQ(why({negotiation(v3, 1, {"_pq_.of_this_client"})}), "<ready>");
    EXPECT_EQ(why({negotiation(v3 + 2, 1, {"_pq_.of_this_client"})}), "<ready>") << "the newest minor version the server speaks";
    const std::string violation = ": a protocol violation";
    EXPECT_EQ(why({negotiation(v3, 1, {"_pq_.of_this_client"}), negotiation(v3, 1, {"_pq_.of_this_client"})}),
              "a second NegotiateProtocolVersion on this link" + violation);
    EXPECT_EQ(why({negotiation(v3, 1, {"_pq_.of_another"})}),
              "a NegotiateProtocolVersion that names _pq_.of_another, an option this client did not send" + violation);
    EXPECT_EQ(why({negotiation(v3, 1, {"search_path"})}),
              "a NegotiateProtocolVersion that names search_path, an option this client did not send" + violation);
    EXPECT_EQ(why({negotiation(v3, 0, {})}), "a NegotiateProtocolVersion, but this client asked for protocol 3.0 and _pq_.of_this_client, none "
                                             "of which it names"
                                                 + violation);
    EXPECT_EQ(why({negotiation(v3, 2, {"_pq_.of_this_client"})}), "a NegotiateProtocolVersion cut short" + violation);
    // A name without its end, and what the count does not say: each was admitted (Huly QB-1440).
    EXPECT_EQ(why({negotiation(v3, 1, {}, "_pq_.of_this_client")}), "a NegotiateProtocolVersion cut short" + violation);
    for (auto const &behind : {std::string{"_pq_.of_another"} + '\0', std::string{"x"}, std::string(1, '\0')})
        EXPECT_EQ(why({negotiation(v3, 1, {"_pq_.of_this_client"}, behind)}),
                  "a NegotiateProtocolVersion that holds more than its 1 names" + violation);
    EXPECT_EQ(why({negotiation(v3, 0, {}, "x")}), "a NegotiateProtocolVersion that holds more than its 0 names" + violation);
    EXPECT_EQ(why({negotiation(2u << 16, 1, {"_pq_.of_this_client"})}),
              "a NegotiateProtocolVersion for protocol 2, and this client asked for 3" + violation);
    EXPECT_EQ(why({negotiation(v3, 1, {"_pq_.of_this_client"})}, false),
              "a NegotiateProtocolVersion that names _pq_.of_this_client, an option this client did not send" + violation);
    EXPECT_EQ(why({auth_ok_msg(), negotiation(v3, 1, {"_pq_.of_this_client"})}),
              "a NegotiateProtocolVersion after AuthenticationOk" + violation);
}

// RFC 5802's server-final-message is `v=` and the signature, extensions behind a comma: a signature that verifies is accepted
// with an extension behind it, and the same one is refused behind anything else.
TEST(AuthExchange, AFinalMessagesSignatureComesFirstAndMayCarryExtensions) {
    const auto play = [](std::string before, std::string behind) -> Play {
        return [before, behind](AuthIo &io, Seen &s, auto const &m) {
            if (begin(io, s, m) && cont(io, s, server_first(s))) {
                const auto v = final_v(salted_password("secret-pw", kSaltRaw, 4096), auth_message(s));
                (void) io.send(in_one_send({auth_request(12, bytes_of(before + v + behind)), ok_ready()}));
            }
            hold(io, s);
        };
    };
    const auto extended = connect_once(play("", ",x=y"));
    EXPECT_TRUE(extended.out.connected) << extended.out.error;
    const auto preceded = connect_once(play("x=y,", ""));
    EXPECT_FALSE(preceded.out.connected);
    EXPECT_NE(preceded.out.error.find("does not contain a signature"), std::string::npos) << preceded.out.error;
}

#endif // QB_HAS_SSL
