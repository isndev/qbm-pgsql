/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file startup-error.cpp
 * @brief System: a startup the server fails with an ErrorResponse leaves the server's error in `error()` (Huly
 *        QB-1283).
 *
 * A server that fails a session's startup -- 53300 when a role's CONNECTION LIMIT or max_connections is reached,
 * 57P03 while it starts up -- sends a FATAL ErrorResponse and closes the link. When the FATAL comes after
 * AuthenticationOk (the role's limit is checked once the role is authenticated), the session was live: the link's
 * loss fails the work in flight (the LISTEN replay queued at AuthenticationOk) with "database disconnected", and until
 * 3.4 that loss also replaced the connection's error, so a connect() refused for a role's connection limit read
 * `peer: database disconnected`. A fake backend on a loopback listener reads the StartupMessage and answers it:
 * AuthenticationOk then the FATAL 53300; the FATAL 57P03 alone (before authentication: the session never live, the
 * control); the FATAL 28P01 alone (a refusal: down with handshake_refused). No daemon.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>

#include <qbm/pgsql/pgsql.h>

#include "../../shared/pg_fake_backend.h"

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;

namespace startup_error_test {

/// A FATAL ErrorResponse: severity, its non-localized form, the SQLSTATE and the message.
std::vector<std::uint8_t>
fatal(std::string const &code, std::string const &message) {
    std::vector<std::uint8_t> body;

    auto field = [&body](char type, std::string const &value) {
        body.push_back(static_cast<std::uint8_t>(type));
        body.insert(body.end(), value.begin(), value.end());
        body.push_back(0);
    };
    field('S', "FATAL");
    field('V', "FATAL");
    field('C', code);
    field('M', message);
    body.push_back(0);
    return backend_msg('E', body);
}

std::vector<std::uint8_t>
authentication_ok() {
    std::vector<std::uint8_t> ok;
    put_i32(ok, 0);
    return backend_msg('R', ok);
}

/// What one connect() ended with.
struct Outcome {
    bool                startup_read = false;
    bool                connected    = false;
    std::string         code;
    std::string         what;
    bool                from_server = false;
    qb::io::down_reason reason      = qb::io::down_reason::user;
};

/// One connect() against a fake backend that reads the StartupMessage, sends `replies`, then closes the link -- as a
/// server does after a startup error.
Outcome
connect_through(std::vector<std::vector<std::uint8_t>> const &replies) {
    Outcome               out;
    qb::io::tcp::listener listener;
    if (listener.listen_v4(0, "127.0.0.1") != qb::io::SocketStatus::Done)
        return out;
    const auto            port = listener.local_endpoint().port();
    std::atomic<bool>     startup_read{false};
    std::thread           backend([&] {
        if (qb::io::socket::handle_read_ready(listener.native_handle(), 5s) <= 0)
            return;
        qb::io::tcp::socket peer;
        if (listener.accept(peer) != qb::io::SocketStatus::Done)
            return;
        std::vector<std::uint8_t> startup;
        if (!read_startup(peer, startup))
            return;
        startup_read = true;
        for (auto const &m : replies)
            if (!send_all(peer, m))
                break;
        peer.disconnect();
    });
    qb::pg::tcp::database db;
    out.connected = qb::io::async::run_sync(db.connect("tcp://test:test@127.0.0.1:" + std::to_string(port) + "[test]"));
    backend.join();
    listener.disconnect();
    out.startup_read = startup_read.load();
    out.code         = db.error().code;
    out.what         = db.error().what();
    out.from_server  = db.error().server_fields() != nullptr;
    out.reason       = db.down_reason();
    return out;
}

} // namespace startup_error_test

using namespace startup_error_test;

// The defect: the FATAL after AuthenticationOk -- the session live -- was replaced by the link's loss.
TEST(PgsqlStartupError, AFatalAfterAuthenticationOkIsTheConnectionsError) {
    const auto o = connect_through({authentication_ok(), fatal("53300", "too many connections for role \"test\"")});
    ASSERT_TRUE(o.startup_read) << "the fake backend read no StartupMessage: the handshake was not tested";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "53300") << "error() is not the server's: " << o.what;
    EXPECT_NE(o.what.find("too many connections for role \"test\""), std::string::npos) << o.what;
    EXPECT_TRUE(o.from_server) << "error() carries no server fields: " << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer) << "53300 is one more attempt, never a refusal";
}

// The control: a FATAL before authentication never met the live session's loss.
TEST(PgsqlStartupError, AFatalBeforeAuthenticationIsTheConnectionsError) {
    const auto o = connect_through({fatal("57P03", "the database system is starting up")});
    ASSERT_TRUE(o.startup_read) << "the fake backend read no StartupMessage: the handshake was not tested";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "57P03") << o.what;
    EXPECT_NE(o.what.find("the database system is starting up"), std::string::npos) << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// A refusal stays a refusal: class 28 ends the connection down with handshake_refused, the server's error kept.
TEST(PgsqlStartupError, ARefusalIsDownRefusedWithTheServersError) {
    const auto o = connect_through({fatal("28P01", "password authentication failed for user \"test\"")});
    ASSERT_TRUE(o.startup_read) << "the fake backend read no StartupMessage: the handshake was not tested";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "28P01") << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::handshake_refused);
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
