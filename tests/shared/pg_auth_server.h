/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file pg_auth_server.h
 * @brief The server's side of PostgreSQL's authentication for fake-backend tests: the suite's certificates, and
 *        servers that complete SCRAM-SHA-256 and SCRAM-SHA-256-PLUS for a known password -- verifying the client's
 *        proof and its channel binding, refusing a proof that does not verify -- or that end the exchange elsewhere
 *        (Huly QB-1286). Only compiled with OpenSSL (QB_HAS_SSL).
 */

#ifndef QBM_PGSQL_TESTS_SHARED_PG_AUTH_SERVER_H
#define QBM_PGSQL_TESTS_SHARED_PG_AUTH_SERVER_H

#ifdef QB_HAS_SSL

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <qb/io/async.h>
#include <qb/io/crypto.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qb/io/tcp/ssl/socket.h>
#include <qbm/pgsql/pgsql.h>

#include "pg_fake_backend.h"
#include "pg_fake_tls.h"
#include "pg_pump.hpp"

namespace qb::pg::test::auth {
using namespace std::chrono_literals;
using namespace qb::pg::test::fake;

/// An authentication request: its code, then what follows it.
inline std::vector<std::uint8_t>
auth_request(std::uint32_t code, std::vector<std::uint8_t> const &rest = {}) {
    std::vector<std::uint8_t> body;
    put_i32(body, code);
    body.insert(body.end(), rest.begin(), rest.end());
    return backend_msg('R', body);
}
inline std::vector<std::uint8_t>
auth_ok_msg() {
    return auth_request(0);
}
inline std::vector<std::uint8_t>
ready_msg() {
    return backend_msg('Z', {'I'});
}
/// Several messages in one send: the client reads them in one read, one dispatch.
inline std::vector<std::uint8_t>
in_one_send(std::initializer_list<std::vector<std::uint8_t>> parts) {
    std::vector<std::uint8_t> out;
    for (auto const &p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}
/// AuthenticationSASL (10): the mechanisms the server offers, each NUL-terminated, then an empty one.
inline std::vector<std::uint8_t>
sasl_offer(std::vector<std::string> const &mechanisms) {
    std::vector<std::uint8_t> rest;
    for (auto const &m : mechanisms) {
        rest.insert(rest.end(), m.begin(), m.end());
        rest.push_back(0);
    }
    rest.push_back(0);
    return auth_request(10, rest);
}
/// AuthenticationSASLContinue (11) carrying `data`.
inline std::vector<std::uint8_t>
sasl_cont(std::string const &data) {
    std::vector<std::uint8_t> rest(data.begin(), data.end());
    rest.push_back(0);
    return auth_request(11, rest);
}

/// A self-signed certificate and its key, made once: the server's on the TLS links of this suite. RSA signed with
/// SHA-256, or Ed25519 -- a signature that has no digest of its own.
struct TestIdentity {
    enum class Signed { rsa_sha256, ed25519 };

    X509     *certificate = nullptr;
    EVP_PKEY *key         = nullptr;

    explicit TestIdentity(Signed how = Signed::rsa_sha256) {
        key             = how == Signed::ed25519 ? EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519") : EVP_RSA_gen(2048);
        certificate     = X509_new();
        X509_NAME *name = X509_NAME_new();
        const bool made =
            key && certificate && name && ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1) == 1
            && X509_gmtime_adj(X509_getm_notBefore(certificate), -3600) != nullptr
            && X509_gmtime_adj(X509_getm_notAfter(certificate), 3600) != nullptr && X509_set_pubkey(certificate, key) == 1
            && X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0) == 1
            && X509_set_subject_name(certificate, name) == 1 && X509_set_issuer_name(certificate, name) == 1
            && X509_sign(certificate, key, how == Signed::ed25519 ? nullptr : EVP_sha256()) > 0;
        X509_NAME_free(name);
        if (!made) {
            X509_free(certificate);
            certificate = nullptr;
        }
    }
    TestIdentity(TestIdentity const &)            = delete;
    TestIdentity &operator=(TestIdentity const &) = delete;
    ~TestIdentity() {
        X509_free(certificate);
        EVP_PKEY_free(key);
    }
};

/// Whether the server's certificate lets qb-io compute the TLS end-point hash.
enum class EndPointHash { computable, not_computable, no_digest, computable_other };

/// A server TLS context presenting the suite's certificate. `no_digest`: the suite's Ed25519 certificate, as a
/// PostgreSQL server may be given one -- its signature has no digest of its own, so RFC 5929 defines no end-point hash
/// for it and qb-io's tls_server_end_point() is empty. `not_computable`: the RSA certificate with its two
/// signatureAlgorithm OIDs -- the certificate's and its TBS's, sha256WithRSAEncryption (1.2.840.113549.1.1.11) --
/// rewritten in the DER to md2WithRSAEncryption (1.2.840.113549.1.1.2). It still parses and its signature no longer
/// verifies; the digest its signature names is one OpenSSL has no method for, so qb-io's tls_server_end_point() is
/// empty WITH a peer certificate -- what anyone who answers the TLS handshake can present to a client that does not
/// verify the certificate, the client's default. No cipher-suite family is needed: an OpenSSL server presents it at
/// its default security level and an unverifying client completes the handshake over it (measured: OpenSSL 4.1.0, TLS
/// 1.3). Falsy when this OpenSSL does not take it.
inline qb::io::ssl::Context
server_tls(EndPointHash hash) {
    static const TestIdentity rsa;
    static const TestIdentity rsa_other; // a second certificate: its own key, its own end-point hash
    static const TestIdentity ed25519{TestIdentity::Signed::ed25519};
    const TestIdentity       &identity = hash == EndPointHash::no_digest ? ed25519 : hash == EndPointHash::computable_other ? rsa_other : rsa;
    if (identity.certificate == nullptr)
        return {};
    X509 *presented = nullptr;
    if (hash != EndPointHash::not_computable) {
        presented = X509_dup(identity.certificate);
    } else {
        static const unsigned char sha256_with_rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
        unsigned char             *der               = nullptr;
        const int                  size              = i2d_X509(identity.certificate, &der);
        int                        rewritten         = 0;
        for (int i = 0; size > 0 && i + static_cast<int>(sizeof sha256_with_rsa) <= size; ++i) {
            if (std::memcmp(der + i, sha256_with_rsa, sizeof sha256_with_rsa) == 0) {
                der[i + static_cast<int>(sizeof sha256_with_rsa) - 1] = 0x02; // ...1.1.2: md2WithRSAEncryption
                ++rewritten;
            }
        }
        const unsigned char *from = der;
        if (rewritten == 2)
            presented = d2i_X509(nullptr, &from, size);
        OPENSSL_free(der);
    }
    SSL_CTX   *ctx   = presented ? SSL_CTX_new(TLS_server_method()) : nullptr;
    const bool taken = ctx && SSL_CTX_use_certificate(ctx, presented) == 1 && SSL_CTX_use_PrivateKey(ctx, identity.key) == 1;
    X509_free(presented);
    if (!taken) {
        SSL_CTX_free(ctx);
        return {};
    }
    return qb::io::ssl::Context::adopt(ctx);
}

/// Read until the peer closes the TLS link (true) or 5 s pass (false).
inline bool
tls_read_until_closed(qb::io::tcp::ssl::socket &session) {
    const auto   deadline = std::chrono::steady_clock::now() + 5s;
    std::uint8_t sink[256];
    for (;;) {
        const int n = session.read(sink, sizeof sink);
        if (n < 0)
            return true;
        if (n == 0 && !wait_tls_io(session, deadline))
            return false;
    }
}

/// The server's side of an authentication, one session per connection, in order -- TLS (PostgreSQL's SSLRequest then a
/// handshake with `tls`) or cleartext (a fixture of the suite).
struct AuthIo {
    std::function<bool(std::uint8_t *, std::size_t)>       recv;
    std::function<bool(std::vector<std::uint8_t> const &)> send;
    std::function<void()>                                  until_closed;
    std::vector<unsigned char>                             end_point; ///< tls-server-end-point of this link's certificate
};
using AuthSession = std::function<void(AuthIo &)>;

class AuthServer {
public:
    /// `hold_before`: per session, how long the server lets the connection wait before it answers it -- its TLS
    /// negotiation or its StartupMessage --: the client's attempt is then making its transport.
    AuthServer(std::vector<AuthSession> sessions, std::optional<qb::io::ssl::Context> tls, std::vector<qb::duration> hold_before = {})
        : _sessions(std::move(sessions))
        , _tls(std::move(tls))
        , _hold_before(std::move(hold_before)) {
        _listening = (!_tls || _tls->ok()) && _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _port   = _listener.local_endpoint().port();
        _thread = std::thread([this] {
            for (std::size_t index = 0; index < _sessions.size(); ++index) {
                auto &session = _sessions[index];
                if (index < _hold_before.size() && _hold_before[index] > qb::duration::zero()) {
                    if (qb::io::socket::handle_read_ready(_listener.native_handle(), 10s) <= 0)
                        break;
                    std::this_thread::sleep_for(_hold_before[index]);
                }
                if (_tls) {
                    qb::io::tcp::ssl::socket s;
                    if (!accept_postgres_tls(_listener, *_tls, s))
                        break;
                    AuthIo io{
                        [&s](std::uint8_t *at, std::size_t n) { return tls_recv_exact(s, at, n); },
                        [&s](std::vector<std::uint8_t> const &m) { return tls_send_all(s, m); },
                        [&s] { (void) tls_read_until_closed(s); },
                        {}
                    };
                    if (X509 *own = SSL_get_certificate(s.ssl_handle())) {
                        unsigned char md[EVP_MAX_MD_SIZE];
                        unsigned int  n = 0;
                        if (X509_digest(own, EVP_sha256(), md, &n) == 1)
                            io.end_point.assign(md, md + n);
                    }
                    ++accepted;
                    session(io);
                    s.disconnect();
                } else {
                    if (qb::io::socket::handle_read_ready(_listener.native_handle(), 10s) <= 0)
                        break;
                    qb::io::tcp::socket peer;
                    if (_listener.accept(peer) != qb::io::SocketStatus::Done)
                        break;
                    AuthIo io{
                        [&peer](std::uint8_t *at, std::size_t n) { return recv_exact(peer, at, n, 5s); },
                        [&peer](std::vector<std::uint8_t> const &m) { return send_all(peer, m); },
                        [&peer] {
                            auto o = read_one(peer, 5s);
                            while (o == peer_read_outcome::data)
                                o = read_one(peer, 5s);
                        },
                        {}
                    };
                    ++accepted;
                    session(io);
                    peer.disconnect();
                }
            }
            ended = true;
        });
    }
    AuthServer(AuthServer const &)            = delete;
    AuthServer &operator=(AuthServer const &) = delete;
    ~AuthServer() {
        join();
    }
    void
    join() {
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
    }
    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    [[nodiscard]] std::uint16_t
    port() const noexcept {
        return _port;
    }
    [[nodiscard]] std::string
    dsn() const {
        return "tcp://test:secret-pw@127.0.0.1:" + std::to_string(_port) + "[test]";
    }
    std::atomic<int>  accepted{0};
    std::atomic<bool> ended{false};

private:
    std::vector<AuthSession>            _sessions;
    std::optional<qb::io::ssl::Context> _tls;
    std::vector<qb::duration>           _hold_before;
    qb::io::tcp::listener               _listener;
    bool                                _listening = false;
    std::uint16_t                       _port      = 0;
    std::thread                         _thread;
};

/// The client's StartupMessage; its parameters, each name and value ended by a null byte, go to @p parameters.
inline bool
read_startup_io(AuthIo &io, std::string *parameters = nullptr) {
    std::uint8_t length[4];
    if (!io.recv(length, sizeof length) || get_i32(length) < 8u || get_i32(length) > 65536u)
        return false;
    std::vector<std::uint8_t> startup(get_i32(length) - 4u);
    if (!io.recv(startup.data(), startup.size()))
        return false;
    if (parameters != nullptr)
        parameters->assign(startup.begin() + 4, startup.end()); // behind the version
    return true;
}

/// One 'p' message from the client, its body; nothing when the client sent none (it closed, or sent another type).
inline std::optional<std::string>
read_p(AuthIo &io) {
    std::uint8_t head[5];
    if (!io.recv(head, sizeof head) || head[0] != 'p' || get_i32(head + 1) < 4u || get_i32(head + 1) > 65536u)
        return std::nullopt;
    std::string body(get_i32(head + 1) - 4u, '\0');
    if (!body.empty() && !io.recv(reinterpret_cast<std::uint8_t *>(body.data()), body.size()))
        return std::nullopt;
    return body;
}

inline std::string
nonce_of(std::string const &message) {
    const auto at = message.find("r=");
    if (at == std::string::npos)
        return {};
    const auto end = message.find(',', at);
    return message.substr(at + 2, end == std::string::npos ? std::string::npos : end - at - 2);
}

inline std::vector<unsigned char>
scram_hmac(std::vector<unsigned char> const &key, std::string const &data) {
    static const unsigned char none = 0;
    std::vector<unsigned char> out(32);
    unsigned int               size = 0;
    HMAC(EVP_sha256(), key.empty() ? &none : key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char *>(data.data()),
         data.size(), out.data(), &size);
    return out;
}

/// A final message whose signature no key of an exchange of this link verifies: a server that took no part in the
/// exchange must be refused whatever it sends there.
inline std::vector<std::uint8_t>
unmatched_final() {
    const auto                signature = scram_hmac(scram_hmac({}, "Server Key"), "");
    const std::string         v         = "v=" + qb::crypto::base64_encode(signature.data(), signature.size());
    std::vector<std::uint8_t> rest(v.begin(), v.end());
    return auth_request(12, rest);
}

/// What a session saw of the client.
struct AuthSeen {
    std::atomic<bool> first_message{false}, final_message{false}, proof_verified{false}, binding_verified{false}, query{false};
    std::atomic<bool> gs2_verified{false}, nonce_verified{false}; ///< the gs2 header and the client-final's nonce checked
    std::string       mechanism, gs2, cbind, final_text;          ///< read after join()
    std::string       expected_cbind;                             ///< "p=tls-server-end-point,," and this link's end-point hash
};

/// A link that takes the client's proof, then drops: 10 -> client-first -> 11 -> client-final -> close.
inline AuthSession
proof_then_drop(std::vector<std::string> mechanisms, std::shared_ptr<AuthSeen> seen) {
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
        const auto fin = read_p(io);
        if (!fin)
            return;
        seen->final_message = true;
        seen->final_text    = *fin;
    };
}

/// A server that skips the continuation: 10 -> client-first -> 12 (a signature of its own, NO 11) -> 0 -> ReadyForQuery, then it holds the
/// session and reads whether the client sends it a query. Without `ask_sasl`, no SASL request at all: 12 then 0.
inline AuthSession
skip_the_continue(std::vector<std::string> mechanisms, std::shared_ptr<AuthSeen> seen, bool ask_sasl = true) {
    return [mechanisms = std::move(mechanisms), seen, ask_sasl](AuthIo &io) {
        if (!read_startup_io(io))
            return;
        if (ask_sasl) {
            if (!io.send(sasl_offer(mechanisms)))
                return;
            if (!read_p(io))
                return;
            seen->first_message = true;
        }
        if (!io.send(in_one_send({unmatched_final(), auth_ok_msg(), ready_msg()})))
            return;
        std::uint8_t tag = 0;
        if (io.recv(&tag, 1) && tag == 'Q')
            seen->query = true;
        io.until_closed();
    };
}

/// PostgreSQL's refusal of a startup it authenticated -- a database that does not exist: FATAL 3D000.
inline std::vector<std::uint8_t>
database_missing() {
    std::vector<std::uint8_t> body;
    for (auto const &[type, value] : std::initializer_list<std::pair<char, std::string>>{
             {'S', "FATAL"}, {'V', "FATAL"}, {'C', "3D000"}, {'M', "database \"no_such_database\" does not exist"}
         }) {
        body.push_back(static_cast<std::uint8_t>(type));
        body.insert(body.end(), value.begin(), value.end());
        body.push_back(0);
    }
    body.push_back(0);
    return backend_msg('E', body);
}

/// PostgreSQL's answer to a SCRAM message it cannot accept -- a gs2 header that contradicts the mechanism chosen, a
/// client-final whose nonce is not the one it sent: FATAL 08P01, "malformed SCRAM message" (auth-scram.c).
inline std::vector<std::uint8_t>
scram_message_refused(std::string const &detail) {
    std::vector<std::uint8_t> body;
    for (auto const &[type, value] : std::initializer_list<std::pair<char, std::string>>{
             {'S', "FATAL"}, {'V', "FATAL"}, {'C', "08P01"}, {'M', "malformed SCRAM message"}, {'D', detail}
         }) {
        body.push_back(static_cast<std::uint8_t>(type));
        body.insert(body.end(), value.begin(), value.end());
        body.push_back(0);
    }
    body.push_back(0);
    return backend_msg('E', body);
}

/// PostgreSQL's answer to a client that did not prove the password: FATAL 28P01.
inline std::vector<std::uint8_t>
password_failed() {
    std::vector<std::uint8_t> body;
    for (auto const &[type, value] : std::initializer_list<std::pair<char, std::string>>{
             {'S', "FATAL"}, {'V', "FATAL"}, {'C', "28P01"}, {'M', "password authentication failed for user \"test\""}
         }) {
        body.push_back(static_cast<std::uint8_t>(type));
        body.insert(body.end(), value.begin(), value.end());
        body.push_back(0);
    }
    body.push_back(0);
    return backend_msg('E', body);
}

/// What a server that completed an exchange sent: its server-first and its final message.
struct ScramRecord {
    std::string server_first, final_message;
};

/// The server's part for a role whose password it KNOWS: a whole SCRAM exchange in which it VERIFIES the client -- the
/// proof against the password, the channel binding against the gs2 header and, for SCRAM-SHA-256-PLUS, this link's
/// certificate hash -- and refuses either that does not verify (28P01), as PostgreSQL does; then its signature,
/// AuthenticationOk and a ready session it keeps until the client closes, or ends after a moment (`lose`: the link cut,
/// a failover). `tamper`: a wrong signature. `record`: what it sent, kept. `first_tail`: what its server-first carries
/// after `i=` -- an extension RFC 5802 lets a server send, part of the AuthMessage both sides compute. `after_ok`: what
/// follows AuthenticationOk -- ReadyForQuery; the startup refused (FATAL 3D000), as PostgreSQL refuses a database that
/// does not exist; or nothing, the link held until the client closes it.
enum class AfterOk { ready, refused, held };
inline AuthSession
scram_server(std::vector<std::string> mechanisms, std::string password, std::shared_ptr<AuthSeen> seen, bool lose = false, bool tamper = false,
             std::shared_ptr<ScramRecord> record = nullptr, std::string first_tail = {}, AfterOk after_ok = AfterOk::ready) {
    return [mechanisms = std::move(mechanisms), password = std::move(password), seen, lose, tamper, record, first_tail = std::move(first_tail),
            after_ok](AuthIo &io) {
        if (!read_startup_io(io) || !io.send(sasl_offer(mechanisms)))
            return;
        const auto initial = read_p(io);
        if (!initial)
            return;
        const auto        nul   = initial->find('\0');
        const std::string first = initial->substr(nul + 5);
        seen->mechanism         = initial->substr(0, nul);
        seen->gs2               = first.substr(0, first.find(",n=") + 1);
        seen->first_message     = true;
        seen->expected_cbind    = std::string{"p=tls-server-end-point,,"} + std::string(io.end_point.begin(), io.end_point.end());
        // The gs2 header says what the mechanism chosen says, as PostgreSQL checks it (auth-scram.c,
        // read_client_first_message): `p=tls-server-end-point` with SCRAM-SHA-256-PLUS and with it only; `y` -- the
        // client binds when it can but thinks this server cannot -- refused where this server offered -PLUS on TLS.
        const bool plus         = seen->mechanism == "SCRAM-SHA-256-PLUS";
        const bool offered_plus = std::find(mechanisms.begin(), mechanisms.end(), "SCRAM-SHA-256-PLUS") != mechanisms.end();
        seen->gs2_verified = plus
                                 ? seen->gs2.rfind("p=tls-server-end-point,", 0) == 0
                                 : seen->gs2.rfind("n,", 0) == 0 || (seen->gs2.rfind("y,", 0) == 0 && !(offered_plus && !io.end_point.empty()));
        if (!seen->gs2_verified) {
            (void) io.send(scram_message_refused("the gs2 header does not match the mechanism chosen"));
            return;
        }
        const std::string bare         = first.substr(seen->gs2.size());
        const std::string server_first = "r=" + nonce_of(first) + "feedfacefeedface,s=MDEyMzQ1,i=4096" + first_tail;
        if (!io.send(sasl_cont(server_first)))
            return;
        const auto fin = read_p(io);
        if (!fin)
            return;
        seen->final_message = true;
        // The client-final's nonce is the one this server sent -- the client's, then its own --, as PostgreSQL checks it
        // (auth-scram.c, read_client_final_message: "Nonce does not match.").
        const auto        r_at = fin->find(",r=");
        const std::string r    = r_at == std::string::npos ? std::string{} : fin->substr(r_at + 3, fin->find(',', r_at + 3) - (r_at + 3));
        seen->nonce_verified   = r == nonce_of(first) + "feedfacefeedface";
        if (!seen->nonce_verified) {
            (void) io.send(scram_message_refused("Nonce does not match."));
            return;
        }
        const std::string without_proof         = fin->substr(0, fin->find(",p="));
        const std::string c                     = without_proof.substr(2, without_proof.find(',') - 2);
        const auto        cbind                 = qb::crypto::base64_decode(c);
        seen->cbind                             = std::string(cbind.begin(), cbind.end());
        const std::string          auth_message = bare + "," + server_first + "," + without_proof;
        const std::string          salt         = "012345"; // base64 "MDEyMzQ1"
        std::vector<unsigned char> salted(32);
        PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()), reinterpret_cast<const unsigned char *>(salt.data()),
                          static_cast<int>(salt.size()), 4096, EVP_sha256(), 32, salted.data());
        // The client's proof: ClientKey = ClientProof XOR HMAC(StoredKey, AuthMessage), and SHA-256(ClientKey) = StoredKey.
        const auto                 client_key = scram_hmac(salted, "Client Key");
        std::vector<unsigned char> stored(32);
        unsigned int               n = 0;
        EVP_Digest(client_key.data(), client_key.size(), stored.data(), &n, EVP_sha256(), nullptr);
        const auto client_signature = scram_hmac(stored, auth_message);
        const auto proof            = qb::crypto::base64_decode(fin->substr(fin->find(",p=") + 3));
        if (proof.size() == 32) {
            std::vector<unsigned char> key(32);
            for (std::size_t i = 0; i < 32; ++i)
                key[i] = proof[i] ^ client_signature[i];
            std::vector<unsigned char> digest(32);
            EVP_Digest(key.data(), key.size(), digest.data(), &n, EVP_sha256(), nullptr);
            seen->proof_verified = digest == stored;
        }
        // The binding: the gs2 header, and for SCRAM-SHA-256-PLUS this link's certificate hash after it.
        const std::string expected_binding =
            seen->gs2 + (seen->mechanism == "SCRAM-SHA-256-PLUS" ? std::string(io.end_point.begin(), io.end_point.end()) : std::string{});
        seen->binding_verified = seen->cbind == expected_binding;
        if (!seen->proof_verified || !seen->binding_verified) { // what does not verify is refused, as PostgreSQL refuses it
            (void) io.send(password_failed());
            return;
        }
        auto signature = scram_hmac(scram_hmac(salted, "Server Key"), auth_message);
        if (tamper)
            signature[0] ^= 0xff;
        const std::string v = "v=" + qb::crypto::base64_encode(signature.data(), signature.size());
        if (record) {
            record->server_first  = server_first;
            record->final_message = v;
        }
        const auto final_message = auth_request(12, std::vector<std::uint8_t>(v.begin(), v.end()));
        if (after_ok == AfterOk::held) {
            if (io.send(in_one_send({final_message, auth_ok_msg()})))
                io.until_closed();
            return;
        }
        if (!io.send(in_one_send({final_message, auth_ok_msg(), after_ok == AfterOk::refused ? database_missing() : ready_msg()}))
            || after_ok == AfterOk::refused)
            return;
        if (lose) {
            std::this_thread::sleep_for(150ms);
            return;
        }
        io.until_closed();
    };
}

/// A trust session: AuthenticationOk alone, then ready until the client closes.
inline AuthSession
trust_session() {
    return [](AuthIo &io) {
        if (!read_startup_io(io) || !io.send(in_one_send({auth_ok_msg(), ready_msg()})))
            return;
        io.until_closed();
    };
}

/// The outcome of connect() on one database, then -- if it came up -- whether a query left for the server.
struct AuthOutcome {
    bool        connected = false, scram = false, bound = false;
    std::string error;
};

template <typename Db>
inline AuthOutcome
connect_once(Db &db, qb::pg::connection_options const &options) {
    AuthOutcome out;
    out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
    out.error     = db.error().what();
    out.scram     = db.scram_authenticated();
    out.bound     = db.used_channel_binding();
    return out;
}

/// A query from a session that came up, and whether the server read it.
template <typename Db>
inline bool
query_reaches(Db &db, std::shared_ptr<AuthSeen> const &seen) {
    db.execute("SELECT secret FROM vault", [](qb::pg::detail::Transaction &, qb::pg::results) {}, [](qb::pg::error::db_error const &) {});
    return qb::pg::test::pump_until([&seen] { return seen->query.load(); }, 3s);
}

} // namespace qb::pg::test::auth

#endif // QB_HAS_SSL
#endif // QBM_PGSQL_TESTS_SHARED_PG_AUTH_SERVER_H
