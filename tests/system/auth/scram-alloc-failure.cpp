/**
 * @file system/auth/scram-alloc-failure.cpp
 * @brief A server that proves the password is never refused for want of memory (Huly QB-1284).
 *
 * The last step of SCRAM-SHA-256 is the server's: its signature, which the client computes too and compares. A
 * signature that differs is a refusal -- the server does not know the password, no attempt can go through, and the
 * connection says `handshake_refused`. An allocation refused while the client computes its own says nothing of the
 * server: that attempt ends, its error names the memory, and the next one may go through.
 *
 * The backend runs the exchange of RFC 5802 in full, on a thread of its own; the client's allocations from the
 * signature's arrival on are refused one at a time, a connection each.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <new>
#include <openssl/evp.h>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/crypto.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_fake_backend.h"
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

namespace scram_alloc_failure_test {

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;
using Octets = std::vector<std::uint8_t>;

thread_local std::size_t refuse_nth = 0; ///< the allocation of this thread refused, counted from 1; 0: none

constexpr char kPassword[] = "test";
constexpr char kSalt[]     = "012345";
constexpr int  kIterations = 4096;

Octets
authentication(std::uint32_t code, std::string_view data) {
    Octets payload;
    put_i32(payload, code);
    payload.insert(payload.end(), data.begin(), data.end());
    return backend_msg('R', payload);
}

/// One session of a server that knows the password -- or, @p impostor, one that does not. It holds its signature until
/// `go`, then sends it with all that makes the session ready, in one write.
struct Backend {
    qb::io::tcp::listener listener;
    std::atomic<bool>     proof_read{false}; ///< the client's proof is here: the signature is the next thing it reads
    std::atomic<bool>     go{false};
    std::thread           thread;

    explicit Backend(bool impostor) {
        if (listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done)
            thread = std::thread([this, impostor] {
                qb::io::tcp::socket client;
                if (qb::io::socket::handle_read_ready(listener.native_handle(), 10s) > 0
                    && listener.accept(client) == qb::io::SocketStatus::Done)
                    serve(client, impostor);
                client.disconnect();
            });
    }
    ~Backend() {
        go = true;
        if (thread.joinable())
            thread.join();
        listener.disconnect();
    }

    [[nodiscard]] std::string
    dsn() const {
        return "tcp://test:" + std::string{kPassword} + "@127.0.0.1:" + std::to_string(listener.local_endpoint().port()) + "[test]";
    }

    void
    serve(qb::io::tcp::socket &client, bool impostor) {
        using qb::crypto;
        Octets body;
        if (!read_startup(client, body) || !send_all(client, authentication(10, std::string_view{"SCRAM-SHA-256\0\0", 15}))
            || !read_typed(client, 'p', body))
            return;
        const std::string first(body.begin(), body.end());
        const auto        bare_at = first.find("n=", first.find(",,"));
        const auto        nonce   = first.find(",r=", bare_at);
        if (bare_at == std::string::npos || nonce == std::string::npos)
            return;
        const std::string bare         = first.substr(bare_at);
        const std::string salt         = crypto::base64_encode(reinterpret_cast<unsigned char const *>(kSalt), sizeof kSalt - 1);
        const std::string server_first = "r=" + first.substr(nonce + 3) + "0123456789abcdef,s=" + salt + ",i=" + std::to_string(kIterations);
        if (!send_all(client, authentication(11, server_first)) || !read_typed(client, 'p', body))
            return;
        const std::string last(body.begin(), body.end());
        const std::string message = bare + "," + server_first + "," + last.substr(0, last.find(",p="));
        // crypto::pbkdf2() derives with HMAC-SHA-1: SCRAM-SHA-256 derives with HMAC-SHA-256.
        const std::string password = impostor ? "another" : kPassword;
        Octets            salted(32);
        if (PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()), reinterpret_cast<unsigned char const *>(kSalt),
                              static_cast<int>(sizeof kSalt - 1), kIterations, EVP_sha256(), static_cast<int>(salted.size()), salted.data())
            != 1)
            return;
        const auto proof = crypto::hmac_sha256(crypto::hmac_sha256(salted, "Server Key"), message);

        Octets     out    = authentication(12, "v=" + crypto::base64_encode(proof.data(), proof.size()));
        const auto append = [&out](Octets const &more) {
            out.insert(out.end(), more.begin(), more.end());
        };
        append(authentication(0, {}));
        Octets backend_key;
        put_i32(backend_key, 1);
        put_i32(backend_key, 2);
        append(backend_msg('K', backend_key));
        append(backend_msg('Z', {'I'}));
        proof_read = true;
        for (const auto end = std::chrono::steady_clock::now() + 10s; !go && std::chrono::steady_clock::now() < end;)
            std::this_thread::sleep_for(100us);
        static_cast<void>(send_all(client, out));
        static_cast<void>(read_one(client, 5s)); // until the client ends the session
    }
};

struct Outcome {
    bool                connected = false;
    bool                refused   = false; ///< an allocation was
    bool                threw     = false; ///< the refusal reached the one who awaits
    bool                ready     = false; ///< the connection says it can take a query
    qb::io::down_reason reason{};
    std::string         what;
};

/// Connects through @p backend, the client's allocation number @p nth from the signature's arrival on refused; 0: none.
Outcome
connect_to(Backend &backend, std::size_t nth) {
    Outcome               out;
    qb::pg::tcp::database db;
    bool                  answered = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        try {
            out.connected = static_cast<bool>(co_await db.connect(backend.dsn()));
        } catch (std::bad_alloc const &) {
            out.threw = true;
        }
        answered = true;
    });
    const auto pass_until = [end = std::chrono::steady_clock::now() + 10s](auto &&done) {
        while (!done() && std::chrono::steady_clock::now() < end)
            qb::io::async::run_for(1ms);
        return done();
    };
    if (!pass_until([&] { return backend.proof_read.load(); })) {
        ADD_FAILURE() << "the premise: the client never sent its proof";
        return out;
    }
    refuse_nth       = nth;
    backend.go       = true;
    const bool ended = pass_until([&] { return answered; });
    out.refused      = nth != 0 && refuse_nth == 0;
    refuse_nth       = 0;
    EXPECT_TRUE(ended) << "allocation " << nth << " refused: connect() never answered";
    out.ready  = db.state() == qb::io::connection_state::ready;
    out.reason = db.down_reason();
    out.what   = db.error().what();
    db.disconnect();
    return out;
}

} // namespace scram_alloc_failure_test

bool
qb::test::global_allocation::admit(std::size_t size) noexcept {
    using scram_alloc_failure_test::refuse_nth;
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // What MSVC's debug library makes for itself in the constructors it declares noexcept: refused, the program ends there.
    if (size <= sizeof(std::_Container_proxy))
        return true;
#endif
    static_cast<void>(size);
    return refuse_nth == 0 || --refuse_nth != 0;
}

using namespace scram_alloc_failure_test;

TEST(PgsqlScramAllocFailure, AServerThatProvesThePasswordIsAccepted) {
    Backend    backend(false);
    const auto out = connect_to(backend, 0);
    EXPECT_TRUE(out.connected) << out.what;
}

TEST(PgsqlScramAllocFailure, AServerThatProvesAnotherPasswordIsRefused) {
    Backend    backend(true);
    const auto out = connect_to(backend, 0);
    EXPECT_FALSE(out.connected);
    EXPECT_EQ(out.reason, qb::io::down_reason::handshake_refused);
    EXPECT_NE(out.what.find("server signature does not match"), std::string::npos) << out.what;
}

TEST(PgsqlScramAllocFailure, NoRefusedAllocationIsARefusalOfTheServer) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: none can be refused";
    std::size_t failed = 0;
    for (std::size_t nth = 1;; ++nth) {
        ASSERT_LT(nth, 2000u) << "the connection never ends asking for memory";
        Backend    backend(false);
        const auto out = connect_to(backend, nth);
        if (!out.refused) {
            EXPECT_TRUE(out.connected) << out.what;
            break;
        }
        EXPECT_EQ(out.ready, out.connected) << "allocation " << nth << " refused" << (out.threw ? ", thrown" : "") << ": " << out.what;
        if (out.connected)
            continue; // what was refused was not needed
        ++failed;
        EXPECT_NE(out.reason, qb::io::down_reason::handshake_refused) << "allocation " << nth << " refused: " << out.what;
        EXPECT_EQ(out.what.find("signature"), std::string::npos) << "allocation " << nth << " refused: " << out.what;
    }
    EXPECT_GT(failed, 0u) << "the premise: a refusal reached the signature's computation";
}
